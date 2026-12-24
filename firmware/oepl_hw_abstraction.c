// -----------------------------------------------------------------------------
//                                   Includes
// -----------------------------------------------------------------------------
#include "oepl_hw_abstraction.h"
#include "oepl_nvm.h"
#include "oepl_app.h"
#include "oepl_radio.h"
#include "oepl_display.h"
#include "oepl_nfc_driver_common.h"

#include "em_cmu.h"
#include "em_gpio.h"
#include "em_emu.h"
#include "em_wdog.h"
#include "em_iadc.h"
#include "em_rmu.h"
#include "em_timer.h"
#include "em_core.h"
#include "gpiointerrupt.h"
#include "sl_sleeptimer.h"
#include "sl_power_manager.h"
#include "app_properties_config.h"

#include <stdio.h>
#include <stdarg.h>

#include "sl_udelay.h"
#include "sl_mx25_flash_shutdown.h"
#include "sl_rail_util_pti_config.h"
#include "oepl_efr32_hwtypes.h"
#include <sl_iostream_handles.h>
#include "sl_rail_util_init.h"
#include "rail.h"

// Todo: abstract away for boards

// -----------------------------------------------------------------------------
//                              Configuration values
// -----------------------------------------------------------------------------
#ifndef HW_ABSTRACTION_DEBUG_PRINT
#define HW_ABSTRACTION_DEBUG_PRINT 1
#endif

// -----------------------------------------------------------------------------
//                              Macros and Typedefs
// -----------------------------------------------------------------------------
#if HW_ABSTRACTION_DEBUG_PRINT
#define DPRINTF(fmt_, ...) oepl_hw_debugprint(DBG_HW, (fmt_), ##__VA_ARGS__)
#else
#define DPRINTF(...)
#endif

// -----------------------------------------------------------------------------
//                          Static Function Declarations
// -----------------------------------------------------------------------------
static void em_cb(sl_power_manager_em_t from, sl_power_manager_em_t to);
static void gpioint_cb(uint8_t pin, void* ctx);
static void hardware_error_handler(void);
static void watchdog_feed_timer_cb(sl_sleeptimer_timer_handle_t *handle, void *data);

// -----------------------------------------------------------------------------
//                                Global Variables
// -----------------------------------------------------------------------------

// -----------------------------------------------------------------------------
//                                Static Variables
// -----------------------------------------------------------------------------
static uint8_t hwid;

static sl_power_manager_em_transition_event_handle_t event_handle;
static const sl_power_manager_em_transition_event_info_t event_info = {
    .event_mask = SL_POWER_MANAGER_EVENT_TRANSITION_ENTERING_EM2 | SL_POWER_MANAGER_EVENT_TRANSITION_ENTERING_EM3 |
                  SL_POWER_MANAGER_EVENT_TRANSITION_LEAVING_EM2 | SL_POWER_MANAGER_EVENT_TRANSITION_LEAVING_EM3,
    .on_event = em_cb
};

static uint8_t button1_hwval, button2_hwval, gpio_hwval, nfcfd_hwval, nfcpwr_hwval, nfcsda_hwval;
static uint8_t white_hwval, red_hwval, blue_hwval, green_hwval;
static void* gpio_cb = NULL;

static bool is_devkit = false;

// Deepsleep entry timer will periodically check if the radio is idle so that
// we can enter deepsleep.
static sl_sleeptimer_timer_handle_t deepsleep_entry_timer_handle;
static sl_sleeptimer_timer_handle_t nfc_poll_timer_handle;

// The watchdog runs from the ULFRCO (1 kHz), also in EM2, and resets the chip
// after 256k cycles (about 4.4 minutes) without a feed. The main loop feeds it.
// A tag can sleep much longer than that, so the feed timer wakes the main loop
// when it hasn't run for a minute.
#define WATCHDOG_FEED_INTERVAL_MS (60 * 1000)
static sl_sleeptimer_timer_handle_t watchdog_feed_timer_handle;
static volatile bool watchdog_feed_due = false;

// -----------------------------------------------------------------------------
//                          Public Function Definitions
// -----------------------------------------------------------------------------

// Override of a GSDK power manager application hook. Tells the power manager
// (called from the main event loop) whether it is OK to go to sleep.
bool app_is_ok_to_sleep(void)
{
  if(oepl_display_is_drawing()) {
    //DPRINTF("$");
    return true;
  } else if(oepl_radio_is_event_pending() || oepl_app_is_event_pending()) {
    DPRINTF("@");
    return false;
  } else {
    return true;
  }
}

// Override of a GSDK power manager application hook. Tells the power manager
// (called from the main event loop) whether the application has events to
// process (otherwise it might go back down to sleep immediately).
sl_power_manager_on_isr_exit_t app_sleep_on_isr_exit(void)
{
  // The things we might have been awoken for:
  // - radio event
  // - button press
  // - application timer (todo)
  // - other subtask event, e.g. display SPI (todo)
  if(oepl_radio_is_event_pending() || oepl_app_is_event_pending() || oepl_display_is_drawing() || watchdog_feed_due) {
    return SL_POWER_MANAGER_WAKEUP;
  } else {
    return SL_POWER_MANAGER_SLEEP;
  }
}

void oepl_hw_watchdog_feed(void)
{
  WDOGn_Feed(WDOG0);
  watchdog_feed_due = false;
  // Restarted on every feed, so the timer only wakes the tag when nothing
  // else has for a minute.
  sl_sleeptimer_restart_timer_ms(&watchdog_feed_timer_handle,
                                 WATCHDOG_FEED_INTERVAL_MS,
                                 watchdog_feed_timer_cb,
                                 NULL, 0, SL_SLEEPTIMER_NO_HIGH_PRECISION_HF_CLOCKS_REQUIRED_FLAG);
}

static void watchdog_feed_timer_cb(sl_sleeptimer_timer_handle_t *handle, void *data)
{
  (void)handle;
  (void)data;
  // Only wake the main loop: feeding from this interrupt would keep the tag
  // alive while the main loop hangs.
  watchdog_feed_due = true;
}

static void nfc_poll_timer_cb(sl_sleeptimer_timer_handle_t *handle, void *data)
{
  (void)handle;
  (void)data;
  //GPIO_PinModeSet((nfcsda_hwval & 0x70) >> 4, nfcsda_hwval & 0xF, gpioModePushPull, 1);
  
  if((nfcfd_hwval & 0x70) == 0x20 ||
     (nfcfd_hwval & 0x70) == 0x30) {
    // FD pin is on port C or D, meaning we need to do manual polling.
    if(GPIO_PinInGet((nfcfd_hwval & 0x70) >> 4, nfcfd_hwval & 0xF)) {
      gpioint_cb(nfcfd_hwval & 0xF, gpio_cb);
    }
  }

  if((nfcpwr_hwval & 0x70) == 0x20 ||
     (nfcpwr_hwval & 0x70) == 0x30) {
    // FD pin is on port C or D, meaning we need to do manual polling.
    if(GPIO_PinInGet((nfcpwr_hwval & 0x70) >> 4, nfcpwr_hwval & 0xF)) {
      gpioint_cb(nfcfd_hwval & 0xF, gpio_cb);
    }
  }

  //GPIO_PinModeSet((nfcsda_hwval & 0x70) >> 4, nfcsda_hwval & 0xF, gpioModeInput, 0);
}

void oepl_hw_init(void)
{
  // Disable these pins, they're decoy pins used to make the SDK's debug EUART config happy
  GPIO_PinModeSet(gpioPortB, 5, gpioModeDisabled, 1);
  GPIO_PinModeSet(gpioPortB, 6, gpioModeDisabled, 1);
  GPIO_PinModeSet(gpioPortB, 7, gpioModeDisabled, 1);
  GPIO_PinModeSet(gpioPortB, 8, gpioModeDisabled, 1);

  const oepl_efr32xg22_tagconfig_t* tagconfig = oepl_efr32xg22_get_config();
  if(tagconfig == NULL) {
    // Shoot this in the ether. It may or may not work since no hardware has been set up.
    DPRINTF("No hardware configuration defined\n");
    while(1) {
      sl_power_manager_sleep();
    }
  }

  // Setup debugprint infrastructure
  extern sl_iostream_instance_info_t sl_iostream_instance_euart_debug_info;
  #if SL_CATALOG_IOSTREAM_RTT_PRESENT
  extern sl_iostream_instance_info_t sl_iostream_instance_rtt_info;
  #endif
#if __has_include("sl_debug_swo.h")
  extern sl_iostream_instance_info_t sl_iostream_instance_swo_info;
#endif

  if(tagconfig->debug->type != DBG_SWO) {
    // Stop messing with the SWO pin as we may be reusing it somewhere else
    GPIO_DbgSWOEnable(false);
    GPIO_PinModeSet((GPIO_Port_TypeDef)GPIO_SWV_PORT, GPIO_SWV_PIN, gpioModeDisabled, 0);
  }

  if(tagconfig->debug->type != DBG_EUART) {
    // Turn off EUART when not in use to avoid it taking control over pins it shouldn't
    extern sl_iostream_uart_t *sl_iostream_uart_euart_debug_handle;
    sl_iostream_uart_deinit(sl_iostream_uart_euart_debug_handle);
  }

  // Set the requested debug print output
  switch(tagconfig->debug->type)
  {
#if __has_include("sl_debug_swo.h")
    case DBG_SWO:
      sl_iostream_set_system_default(sl_iostream_instance_swo_info.handle);
      break;
#endif
    #if defined(SEGGER_RTT_SECTION)
    case DBG_RTT:
      sl_iostream_set_system_default(sl_iostream_instance_rtt_info.handle);
      break;
    #endif
    case DBG_EUART:
      // Adjust the pinout for the EUART
      GPIO_PinModeSet(tagconfig->debug->output.euart.tx.port, tagconfig->debug->output.euart.tx.pin, gpioModePushPull, 1);

      GPIO->EUARTROUTE->TXROUTE = (tagconfig->debug->output.euart.tx.port << _GPIO_EUART_TXROUTE_PORT_SHIFT)
                                | (tagconfig->debug->output.euart.tx.pin << _GPIO_EUART_TXROUTE_PIN_SHIFT);
      if(tagconfig->debug->output.euart.rx.port != gpioPortInvalid) {
        GPIO_PinModeSet(tagconfig->debug->output.euart.rx.port, tagconfig->debug->output.euart.rx.pin, gpioModeInputPull, 1);
        GPIO->EUARTROUTE->RXROUTE = (tagconfig->debug->output.euart.rx.port << _GPIO_EUART_RXROUTE_PORT_SHIFT)
                                  | (tagconfig->debug->output.euart.rx.pin << _GPIO_EUART_RXROUTE_PIN_SHIFT);
      }

      if(tagconfig->debug->output.euart.enable.port != gpioPortInvalid) {
        GPIO_PinModeSet(tagconfig->debug->output.euart.enable.port, tagconfig->debug->output.euart.enable.pin, gpioModePushPull, 1);
      }

      sl_iostream_set_system_default(sl_iostream_instance_euart_debug_info.handle);
      break;
    default:
      DPRINTF("Unrecognised debug output\n");
      while(1) {
        sl_power_manager_sleep();
      }
  }

  // Now that we have debug output, log a message if we're coming back from a HW error
  uint32_t resetCause = RMU_ResetCauseGet();
  RMU_ResetCauseClear();

  if (resetCause & EMU_RSTCAUSE_WDOG0) {
    DPRINTF("*** Rebooted by the watchdog (a hang, or a caught hardware fault) ***\n");
  }

  CMU_ClockEnable(cmuClock_WDOG0, true);
  CMU_ClockSelectSet(cmuClock_WDOG0, cmuSelect_ULFRCO);

  // Arm the watchdog. It keeps counting in EM2, and stops while a debugger has
  // the core halted.
  WDOG_Init_TypeDef wdog_init = WDOG_INIT_DEFAULT;
  wdog_init.em2Run = true;
  wdog_init.em3Run = true;
  wdog_init.perSel = wdogPeriod_256k;
  WDOGn_Init(WDOG0, &wdog_init);
  oepl_hw_watchdog_feed();

  // Setup flash
  if(tagconfig->hwtype == BRD4402B_WSTK ||
     tagconfig->hwtype == BRD4402B_WSTK_EPD ||
     tagconfig->hwtype == MODCHIP_HD150) {
    is_devkit = true;
    //oepl_hw_flash_deepsleep();
  }
  
  // Setup pins
  if(tagconfig->gpio) {
    if(tagconfig->gpio->button1.port != gpioPortInvalid) {
      GPIO_PinModeSet(tagconfig->gpio->button1.port, tagconfig->gpio->button1.pin, gpioModeInputPullFilter, 1);
      button1_hwval = 0x80 | tagconfig->gpio->button1.port << 4| tagconfig->gpio->button1.pin;
    } else {
      button1_hwval = 0;
    }

    if(tagconfig->gpio->button2.port != gpioPortInvalid) {
      GPIO_PinModeSet(tagconfig->gpio->button2.port, tagconfig->gpio->button2.pin, gpioModeInputPullFilter, 1);
      button2_hwval = 0x80 | tagconfig->gpio->button2.port << 4| tagconfig->gpio->button2.pin;
    } else {
      button2_hwval = 0;
    }

    if(tagconfig->gpio->gpio.port != gpioPortInvalid) {
      GPIO_PinModeSet(tagconfig->gpio->gpio.port, tagconfig->gpio->gpio.pin, gpioModeInput, 1);
      gpio_hwval = 0x80 | tagconfig->gpio->gpio.port << 4 | tagconfig->gpio->gpio.pin;
    } else {
      gpio_hwval = 0;
    }

    if(tagconfig->gpio->nfc_fd.port != gpioPortInvalid) {
      GPIO_PinModeSet(tagconfig->gpio->nfc_fd.port, tagconfig->gpio->nfc_fd.pin, gpioModeInput, 0);
      nfcfd_hwval = 0x80 | tagconfig->gpio->nfc_fd.port << 4| tagconfig->gpio->nfc_fd.pin;
    } else {
      nfcfd_hwval = 0;
    }

    nfcpwr_hwval = 0;
    nfcsda_hwval = 0;
  } else {
    button1_hwval = 0;
    button2_hwval = 0;
    gpio_hwval = 0;
    nfcfd_hwval = 0;
    nfcpwr_hwval = 0;
    nfcsda_hwval = 0;
  }

  // Setup led(s)
  if(tagconfig->led) {
    if(tagconfig->led->white.port != gpioPortInvalid) {
      GPIO_PinModeSet(tagconfig->led->white.port, tagconfig->led->white.pin, gpioModePushPull, 1);
      white_hwval =  0x80 | tagconfig->led->white.port << 4| tagconfig->led->white.pin;
    } else {
      white_hwval = 0;
    }
    if(tagconfig->led->red.port != gpioPortInvalid) {
      GPIO_PinModeSet(tagconfig->led->red.port, tagconfig->led->red.pin, gpioModePushPull, 1);
      red_hwval =  0x80 | tagconfig->led->red.port << 4| tagconfig->led->red.pin;
    } else {
      red_hwval = 0;
    }
    if(tagconfig->led->green.port != gpioPortInvalid) {
      GPIO_PinModeSet(tagconfig->led->green.port, tagconfig->led->green.pin, gpioModePushPull, 1);
      green_hwval =  0x80 | tagconfig->led->green.port << 4| tagconfig->led->green.pin;
    } else {
      green_hwval = 0;
    }
    if(tagconfig->led->blue.port != gpioPortInvalid) {
      GPIO_PinModeSet(tagconfig->led->blue.port, tagconfig->led->blue.pin, gpioModePushPull, 1);
      blue_hwval =  0x80 | tagconfig->led->blue.port << 4| tagconfig->led->blue.pin;
    } else {
      blue_hwval = 0;
    }
  } else {
    white_hwval = 0;
    red_hwval = 0;
    green_hwval = 0;
    blue_hwval = 0;
  }

  // Setup NFC is done ad-hoc since it may involve power up/down of the NFC chip
  if(tagconfig->nfc) {
    if(oepl_nfc_init()) {
      nfcpwr_hwval = 0x80 | (tagconfig->nfc->power.port << 4) | tagconfig->nfc->power.pin;
      nfcsda_hwval = 0x80 | (tagconfig->nfc->SDA.port << 4) | tagconfig->nfc->SDA.pin;
    }
  }

  // Setup power manager infrastructure
  sl_power_manager_subscribe_em_transition_event(&event_handle, &event_info);

  // Setup application NVM
  oepl_nvm_status_t status = oepl_nvm_init_default();
  if(status == NVM_ERROR) {
    // Clean our slate
    DPRINTF("Need to autodetect, lost NVM\n");
    oepl_nvm_factory_reset(oepl_efr32xg22_get_oepl_hwid());
  }

#ifndef CUSTOM_BUILD
  if(oepl_nvm_setting_get(OEPL_HWID, &hwid, sizeof(hwid)) != NVM_SUCCESS) {
    // Clean our slate
    DPRINTF("Need to autodetect, lost NVM\n");
    oepl_nvm_factory_reset(oepl_efr32xg22_get_oepl_hwid());
  }

  // Cache our HWID
  oepl_nvm_setting_get(OEPL_HWID, &hwid, sizeof(hwid));
#else
 hwid = oepl_efr32xg22_get_oepl_hwid();
#endif
  DPRINTF("Hello OEPL tag type 0x%02x\n", hwid);

  size_t slots, slot_size;
  oepl_nvm_get_num_img_slots(&slots, &slot_size);
  DPRINTF("Have %d image slots of %d bytes\n", slots, slot_size);

  // Setup display
  oepl_efr32xg22_displayparams_t displayconfig;
  bool is_valid = oepl_efr32xg22_get_displayparams(&displayconfig);
  if(!is_valid) {
    // Go to EM4: sleeping in EM2 forever would let the watchdog reset the tag
    // over and over.
    oepl_hw_crash(DBG_HW, false, "Error: no valid display configuration\n");
    while(1) {
      sl_power_manager_sleep();
    }
  }

  oepl_display_init(&displayconfig);
}

// A dimmed colour on the RGB LED comes from TIMER1 in PWM mode (TIMER0 is used
// by RAIL). A TIMER doesn't run in EM2, so the CPU is kept in EM1 while a
// dimmed colour is on. Full-brightness colours are driven by GPIO instead.
#define LED_PWM_TIMER         TIMER1
#define LED_PWM_TIMER_CLOCK   cmuClock_TIMER1
#define LED_PWM_TIMER_IDX     1
#define LED_PWM_FREQ_HZ       16000
static bool led_pwm_active = false;

static void led_pwm_route(uint8_t cc, uint8_t hwval, uint32_t level, uint32_t max_level, uint32_t top)
{
  if(!hwval || level == 0) {
    // Not routed: the pin keeps its GPIO level, which is off
    return;
  }
  TIMER_InitCC_TypeDef cc_init = TIMER_INITCC_DEFAULT;
  cc_init.mode = timerCCModePWM;
  // The LEDs are active low: invert, so that the duty cycle is the on time
  cc_init.outInvert = true;
  TIMER_InitCC(LED_PWM_TIMER, cc, &cc_init);
  // A compare value above TOP keeps the output on for the whole period
  TIMER_CompareSet(LED_PWM_TIMER, cc, level >= max_level ? top + 1 : (top * level) / max_level);

  uint32_t route = (((hwval & 0x70) >> 4) << _GPIO_TIMER_CC0ROUTE_PORT_SHIFT)
                   | ((hwval & 0x0F) << _GPIO_TIMER_CC0ROUTE_PIN_SHIFT);
  switch(cc) {
    case 0:
      GPIO->TIMERROUTE[LED_PWM_TIMER_IDX].CC0ROUTE = route;
      GPIO->TIMERROUTE[LED_PWM_TIMER_IDX].ROUTEEN |= GPIO_TIMER_ROUTEEN_CC0PEN;
      break;
    case 1:
      GPIO->TIMERROUTE[LED_PWM_TIMER_IDX].CC1ROUTE = route;
      GPIO->TIMERROUTE[LED_PWM_TIMER_IDX].ROUTEEN |= GPIO_TIMER_ROUTEEN_CC1PEN;
      break;
    case 2:
      GPIO->TIMERROUTE[LED_PWM_TIMER_IDX].CC2ROUTE = route;
      GPIO->TIMERROUTE[LED_PWM_TIMER_IDX].ROUTEEN |= GPIO_TIMER_ROUTEEN_CC2PEN;
      break;
  }
}

// The LEDs are active low
static void led_gpio_set(uint8_t hwval, bool on)
{
  if(!hwval) {
    return;
  }
  if(on) {
    GPIO_PinOutClear((hwval & 0x70) >> 4, hwval & 0x0F);
  } else {
    GPIO_PinOutSet((hwval & 0x70) >> 4, hwval & 0x0F);
  }
}

static void led_pwm_stop(void)
{
  if(!led_pwm_active) {
    return;
  }
  // Unroute first: the pins go back to their GPIO level (high, off)
  GPIO->TIMERROUTE[LED_PWM_TIMER_IDX].ROUTEEN = 0;
  TIMER_Enable(LED_PWM_TIMER, false);
  TIMER_Reset(LED_PWM_TIMER);
  CMU_ClockEnable(LED_PWM_TIMER_CLOCK, false);
  sl_power_manager_remove_em_requirement(SL_POWER_MANAGER_EM1);
  led_pwm_active = false;
}

/**************************************************************************//**
 * Turn the LED on in an RGB332 colour (rrrgggbb: each channel's value sets its
 * brightness), or off. On tags with only a white LED, any colour is white.
 * Can be called from interrupt context.
 *****************************************************************************/
void oepl_hw_set_led(uint8_t color, bool on)
{
  CORE_DECLARE_IRQ_STATE;
  CORE_ENTER_CRITICAL();
  if(red_hwval || green_hwval || blue_hwval) {
    led_pwm_stop();
    led_gpio_set(red_hwval, false);
    led_gpio_set(green_hwval, false);
    led_gpio_set(blue_hwval, false);
    uint32_t red = (color >> 5) & 0x07, green = (color >> 2) & 0x07, blue = color & 0x03;
    if(on && (red == 0 || red == 7) && (green == 0 || green == 7) && (blue == 0 || blue == 3)) {
      // Every channel is off or at full brightness: drive the pins directly.
      // GPIO keeps its state in EM2, so the CPU can sleep during the flash.
      led_gpio_set(red_hwval, red != 0);
      led_gpio_set(green_hwval, green != 0);
      led_gpio_set(blue_hwval, blue != 0);
    } else if(on && ((red && red_hwval) || (green && green_hwval) || (blue && blue_hwval))) {
      sl_power_manager_add_em_requirement(SL_POWER_MANAGER_EM1);
      led_pwm_active = true;
      CMU_ClockEnable(LED_PWM_TIMER_CLOCK, true);
      TIMER_Init_TypeDef init = TIMER_INIT_DEFAULT;
      init.enable = false;
      TIMER_Init(LED_PWM_TIMER, &init);
      uint32_t top = CMU_ClockFreqGet(LED_PWM_TIMER_CLOCK) / LED_PWM_FREQ_HZ - 1;
      TIMER_TopSet(LED_PWM_TIMER, top);
      led_pwm_route(0, red_hwval, red, 7, top);
      led_pwm_route(1, green_hwval, green, 7, top);
      led_pwm_route(2, blue_hwval, blue, 3, top);
      TIMER_Enable(LED_PWM_TIMER, true);
    }
  } else if(white_hwval) {
    if(on && color != 0) {
      GPIO_PinOutClear((white_hwval & 0x70) >> 4, white_hwval & 0x0F);
    } else {
      GPIO_PinOutSet((white_hwval & 0x70) >> 4, white_hwval & 0x0F);
    }
  }
  CORE_EXIT_CRITICAL();
}

static void gpioint_cb(uint8_t pin, void* ctx)
{
  if(ctx == NULL) {
    return;
  }

  if(button1_hwval && (pin == (button1_hwval & 0xF))) {
    ((oepl_hw_gpio_cb_t)ctx)(BUTTON_1, RISING);
  }
  if(button2_hwval && (pin == (button2_hwval & 0xF))) {
    ((oepl_hw_gpio_cb_t)ctx)(BUTTON_2, RISING);
  }
  if(gpio_hwval && (pin == (gpio_hwval & 0xF))) {
    ((oepl_hw_gpio_cb_t)ctx)(GENERIC_GPIO, RISING);
  }
  if(nfcfd_hwval && (pin == (nfcfd_hwval & 0xF)) && !oepl_nfc_is_writing()) {
    ((oepl_hw_gpio_cb_t)ctx)(NFC_WAKE, RISING);
  }
}

void oepl_hw_init_gpio(oepl_hw_gpio_cb_t cb)
{
  gpio_cb = cb;
  if(button1_hwval) {
    unsigned int interrupt = GPIOINT_CallbackRegisterExt(
      button1_hwval & 0xF,
      gpioint_cb,
      cb);
    GPIO_ExtIntConfig((button1_hwval & 0x70) >> 4,
                      button1_hwval & 0xF,
                      interrupt,
                      true,
                      false,
                      true);
    GPIO_IntClear(1<<(button1_hwval & 0xF));
    GPIO_IntEnable(1<<(button1_hwval & 0xF));
    DPRINTF("Registered interrupt on pin %d for Button 1\n", (button1_hwval & 0xF));
  }

  if(button2_hwval) {
    unsigned int interrupt = GPIOINT_CallbackRegisterExt(
      button2_hwval & 0xF,
      gpioint_cb,
      cb);
    GPIO_ExtIntConfig((button2_hwval & 0x70) >> 4,
                      button2_hwval & 0xF,
                      interrupt,
                      true,
                      false,
                      true);
    GPIO_IntClear(1<<(button2_hwval & 0xF));
    GPIO_IntEnable(1<<(button2_hwval & 0xF));
    DPRINTF("Registered interrupt on pin %d for Button 2\n", (button2_hwval & 0xF));
  }

  if(gpio_hwval) {
    unsigned int interrupt = GPIOINT_CallbackRegisterExt(
      gpio_hwval & 0xF,
      gpioint_cb,
      cb);
    GPIO_ExtIntConfig((gpio_hwval & 0x70) >> 4,
                      gpio_hwval & 0xF,
                      interrupt,
                      true,
                      false,
                      true);
    GPIO_IntClear(1<<(gpio_hwval & 0xF));
    GPIO_IntEnable(1<<(gpio_hwval & 0xF));
    DPRINTF("Registered interrupt on pin %d for GPIO\n", (gpio_hwval & 0xF));
  }

  if(nfcfd_hwval) {
    unsigned int interrupt = GPIOINT_CallbackRegisterExt(
      nfcfd_hwval & 0xF,
      gpioint_cb,
      cb);
    GPIO_ExtIntConfig((nfcfd_hwval & 0x70) >> 4,
                      nfcfd_hwval & 0xF,
                      interrupt,
                      true,
                      false,
                      true);
    GPIO_IntClear(1<<(nfcfd_hwval & 0xF));
    GPIO_IntEnable(1<<(nfcfd_hwval & 0xF));
    DPRINTF("Registered interrupt on pin %d for NFC field detect\n", (nfcfd_hwval & 0xF));
  }
}

bool oepl_hw_get_temperature(int8_t* temperature_degc)
{
  *temperature_degc = (int8_t)EMU_TemperatureGet();
  //EMU->CTRL &= ~EMU_CTRL_EM2DBGEN;
  return true;
}

#define IADC_VREF_MV 1210

bool oepl_hw_get_voltage(uint16_t* voltage_mv, bool force_measurement)
{
  static uint32_t last_measurement_ticks = 0;
  static uint16_t voltage_reading_cache = 0;

  if(force_measurement
     || sl_sleeptimer_tick_to_ms(sl_sleeptimer_get_tick_count() - last_measurement_ticks) > 60*60*1000
     || voltage_reading_cache == 0) {
    // Declare init structs
    IADC_Init_t init = IADC_INIT_DEFAULT;
    IADC_AllConfigs_t initAllConfigs = IADC_ALLCONFIGS_DEFAULT;
    IADC_InitSingle_t initSingle = IADC_INITSINGLE_DEFAULT;
    IADC_SingleInput_t initSingleInput = IADC_SINGLEINPUT_DEFAULT;

    // Enable IADC0 clock
    CMU_ClockEnable(cmuClock_IADC0, true);
    
    // Reset IADC to reset configuration in case it has been modified by
    // other code
    IADC_reset(IADC0);

    // Select clock for IADC
    CMU_ClockSelectSet(cmuClock_IADCCLK, cmuSelect_FSRCO);  // FSRCO - 20MHz

    // Modify init structs and initialize
    init.warmup = iadcWarmupNormal;

    // Set the HFSCLK prescale value here
    init.srcClkPrescale = IADC_calcSrcClkPrescale(IADC0, 20000000, 0);

    // Configuration 0 is used by both scan and single conversions by default
    // Use internal bandgap (supply voltage in mV) as reference
    initAllConfigs.configs[0].reference = iadcCfgReferenceInt1V2;
    initAllConfigs.configs[0].vRef = IADC_VREF_MV;
    initAllConfigs.configs[0].osrHighSpeed = iadcCfgOsrHighSpeed2x;
    initAllConfigs.configs[0].analogGain = iadcCfgAnalogGain1x;

    // Divides CLK_SRC_ADC to set the CLK_ADC frequency
    initAllConfigs.configs[0].adcClkPrescale = IADC_calcAdcClkPrescale(IADC0,
                                              10000000,
                                              0,
                                              iadcCfgModeNormal,
                                              init.srcClkPrescale);

    // Assign pins to positive and negative inputs in differential mode
    initSingleInput.posInput   = iadcPosInputAvdd;
    initSingleInput.negInput   = iadcNegInputGnd;

    // Initialize the IADC
    IADC_init(IADC0, &init, &initAllConfigs);

    // Initialize the Single conversion inputs
    IADC_initSingle(IADC0, &initSingle, &initSingleInput);

    // Start IADC conversion
    IADC_command(IADC0, iadcCmdStartSingle);

    // Wait for conversion to be complete
    while((IADC0->STATUS & (_IADC_STATUS_CONVERTING_MASK
                | _IADC_STATUS_SINGLEFIFODV_MASK)) != IADC_STATUS_SINGLEFIFODV);

    // Get ADC result
    uint32_t sample = IADC_pullSingleFifoResult(IADC0).data;
    voltage_reading_cache = ((sample * 4 * IADC_VREF_MV) / 4095);

    IADC_command(IADC0, iadcCmdStopSingle);
    IADC_reset(IADC0);
    CMU_ClockEnable(cmuClock_IADC0, false);
    
    last_measurement_ticks = sl_sleeptimer_get_tick_count();
    DPRINTF("Supply voltage %d mv\n", voltage_reading_cache);

    uint16_t lowbat_voltage;
    if(oepl_nvm_setting_get(OEPL_LOWBAT_VOLTAGE_MV, &lowbat_voltage, sizeof(lowbat_voltage)) == NVM_SUCCESS) {
      if(voltage_reading_cache <= lowbat_voltage) {
        oepl_display_set_overlay(ICON_LOW_BATTERY, true);
      } else {
        oepl_display_set_overlay(ICON_LOW_BATTERY, false);
      }
    }
  }
  *voltage_mv = voltage_reading_cache;
  return true;
}

uint8_t oepl_hw_get_hwid(void)
{
  return hwid;
}

uint8_t oepl_hw_get_capabilities(void)
{
  return oepl_efr32xg22_get_oepl_hwcapa(); 
}

uint16_t oepl_hw_get_swversion(void)
{
  extern char linker_vectors_begin;
  void** vtable = (void*)(&linker_vectors_begin);

  ApplicationProperties_t* appinfo_p = (ApplicationProperties_t*)vtable[13];
  if(appinfo_p != NULL) {
    return appinfo_p->app.version;
  } else {
    return SL_APPLICATION_VERSION;
  }
}

const char* oepl_hw_get_swsuffix(void)
{
#if defined(GIT_COMMIT_ID)
  return GIT_COMMIT_ID;
#else
  return "Dev";
#endif
}

bool oepl_hw_nfc_write_url(const uint8_t* url_buffer, size_t length)
{
  return oepl_nfc_write_url(url_buffer, length);
}

bool oepl_hw_nfc_write_raw(const uint8_t* raw_buffer, size_t length)
{
  return oepl_nfc_write_raw(raw_buffer, length);
}

static void deepsleep_timer_cb(sl_sleeptimer_timer_handle_t *handle, void *data)
{
  (void) handle;
  (void) data;
  if(RAIL_GetRadioState(sl_rail_util_get_handle(SL_RAIL_UTIL_HANDLE_INST0)) & RAIL_RF_STATE_IDLE) {
    // Waking up from EM4 will take us through reset, so set all interface pins back to idle state here.
    const oepl_efr32xg22_tagconfig_t* tagconfig = oepl_efr32xg22_get_config();
    if(tagconfig->debug && tagconfig->debug->type == DBG_EUART) {
      GPIO_PinModeSet(tagconfig->debug->output.euart.tx.port, tagconfig->debug->output.euart.tx.pin, gpioModeDisabled, 1);
      if(tagconfig->debug->output.euart.rx.port != gpioPortInvalid) {
        GPIO_PinModeSet(tagconfig->debug->output.euart.rx.port, tagconfig->debug->output.euart.rx.pin, gpioModeDisabled, 1);
      }
      if(tagconfig->debug->output.euart.enable.port != gpioPortInvalid) {
        GPIO_PinModeSet(tagconfig->debug->output.euart.enable.port, tagconfig->debug->output.euart.enable.pin, gpioModeDisabled, 1);
      }
    }

    // Turn off LEDs
    if(tagconfig->led) {
      if(tagconfig->led->white.port != gpioPortInvalid) {
        GPIO_PinModeSet(tagconfig->led->white.port, tagconfig->led->white.pin, gpioModeDisabled, 1);
      }
      if(tagconfig->led->red.port != gpioPortInvalid) {
        GPIO_PinModeSet(tagconfig->led->red.port, tagconfig->led->red.pin, gpioModeDisabled, 1);
      }
      if(tagconfig->led->blue.port != gpioPortInvalid) {
        GPIO_PinModeSet(tagconfig->led->blue.port, tagconfig->led->blue.pin, gpioModeDisabled, 1);
      }
      if(tagconfig->led->green.port != gpioPortInvalid) {
        GPIO_PinModeSet(tagconfig->led->green.port, tagconfig->led->green.pin, gpioModeDisabled, 1);
      }
    }

    // Enter EM4
    EMU_EM4Init_TypeDef em4init;
    em4init.em4State = emuEM4Shutoff;
    em4init.retainLfxo = false;
    em4init.retainLfrco = false;
    em4init.retainUlfrco = false;
    em4init.pinRetentionMode = emuPinRetentionEm4Exit;

    uint32_t em4mask = 0;
    if(tagconfig->gpio) {
      em4mask |= tagconfig->gpio->button1_em4wuval;
      em4mask |= tagconfig->gpio->button2_em4wuval;
      em4mask |= tagconfig->gpio->nfc_fd_em4wuval;
    }

    DPRINTF("Wakeup mask from EM4: 0x%08lx\n", em4mask);

    EMU_EM4Init(&em4init);
    GPIO_EM4EnablePinWakeup(em4mask, 0);
    EMU_EnterEM4();
  } else {
    // Postpone 5 more ms
    sl_sleeptimer_start_timer_ms(&deepsleep_entry_timer_handle,
                               5, deepsleep_timer_cb,
                               NULL, 0, SL_SLEEPTIMER_NO_HIGH_PRECISION_HF_CLOCKS_REQUIRED_FLAG);
  }
}

void oepl_hw_enter_deepsleep(void)
{
  if(is_devkit) {
    sl_mx25_flash_shutdown();
  }
  // Todo: cut power to the EPD if possible
  // Todo: cut power to the NFC if possible

  sl_sleeptimer_start_timer_ms(&deepsleep_entry_timer_handle,
                               5, deepsleep_timer_cb,
                               NULL, 0, SL_SLEEPTIMER_NO_HIGH_PRECISION_HF_CLOCKS_REQUIRED_FLAG);
}

bool oepl_hw_get_screen_properties(size_t* x, size_t* y, size_t* bpp)
{
  oepl_efr32xg22_displayparams_t displayparams;
  bool retval = oepl_efr32xg22_get_displayparams(&displayparams);
  if(retval) {
    *x = displayparams.xres;
    *y = displayparams.yres;
    *bpp = 1 + (displayparams.have_thirdcolor ? 1 : 0);
  }
  return retval;
}

bool oepl_hw_get_screen_controller(uint8_t* controller_type)
{
  oepl_efr32xg22_displayparams_t displayparams;
  bool retval = oepl_efr32xg22_get_displayparams(&displayparams);
  if(retval) {
    *controller_type = displayparams.ctrl;
  }
  return retval;
}

// ----------------------- External flash --------------------------------------
void oepl_hw_flash_deepsleep(void)
{
  if(is_devkit) {
    sl_mx25_flash_shutdown();
  }
}

void oepl_hw_flash_wake(void)
{
  if(is_devkit) {
    CMU_ClockEnable(cmuClock_GPIO, true);
    GPIO_PinModeSet(SL_MX25_FLASH_SHUTDOWN_CS_PORT, SL_MX25_FLASH_SHUTDOWN_CS_PIN, gpioModePushPull, 1);
    // Wake up flash in case the device is in deep power down mode already.
    GPIO_PinOutClear(SL_MX25_FLASH_SHUTDOWN_CS_PORT, SL_MX25_FLASH_SHUTDOWN_CS_PIN);
    sl_udelay_wait(20);                  // wait for tCRDP=20us
    GPIO_PinOutSet(SL_MX25_FLASH_SHUTDOWN_CS_PORT, SL_MX25_FLASH_SHUTDOWN_CS_PIN);
    sl_udelay_wait(35);                  // wait for tRDP=35us
    GPIO_PinModeSet(SL_MX25_FLASH_SHUTDOWN_CS_PORT, SL_MX25_FLASH_SHUTDOWN_CS_PIN, gpioModeDisabled, 1);
  }
}

// ----------------------- Crash / Debug ---------------------------------------
void oepl_hw_reboot(void)
{
  NVIC_SystemReset();
}

void oepl_hw_crash(oepl_hw_debug_module_t module, bool reboot, const char* fmt, ...)
{
  switch(module) {
    case DBG_APP:
      printf("\n[APP-CRASH] ");
      break;
    case DBG_HW:
      printf("\n[HW-CRASH] ");
      break;
    case DBG_RADIO:
      printf("\n[RADIO-CRASH] ");
      break;
    case DBG_GPIO:
      printf("\n[GPIO-CRASH] ");
      break;
    case DBG_LED:
      printf("\n[LED-CRASH] ");
      break;
    case DBG_DISPLAY:
      printf("\n[DISP-CRASH] ");
      break;
    case DBG_NVM:
      printf("\n[NVM-CRASH] ");
      break;
    case DBG_FLASH:
      printf("\n[FLASH-CRASH] ");
      break;
    case DBG_NFC:
      printf("\n[NFC-CRASH] ");
      break;
    case DBG_OTHER:
      printf("\n[OTHER-CRASH] ");
      break;
  }
  
  va_list argp;
  va_start(argp, fmt);
  vprintf(fmt, argp);
  va_end(argp);

  if(reboot) {
    printf("-----------------------------------------\n");
    printf("Rebooting\n");
    printf("-----------------------------------------\n");
    oepl_hw_reboot();
  } else {
    printf("-----------------------------------------\n");
    printf("Sleeping forever\n");
    printf("-----------------------------------------\n");
    // In case of crashes early in the program, delay sleep entry such that
    // we can still connect a debugger.
    for(size_t i = 0; i < 10; i++) {
      sl_udelay_wait(100000);
    }
    oepl_hw_enter_deepsleep();
  }
}

#if GLOBAL_DEBUG_ENABLE
void oepl_hw_debugprint(oepl_hw_debug_module_t module, const char* fmt, ...)
{
  static oepl_hw_debug_module_t last_seen = DBG_OTHER;
  if(module != last_seen) {
    switch(module) {
      case DBG_APP:
        printf("\n[APP]");
        break;
      case DBG_HW:
        printf("\n[HW]");
        break;
      case DBG_RADIO:
        printf("\n[RADIO]");
        break;
      case DBG_GPIO:
        printf("\n[GPIO]");
        break;
      case DBG_LED:
        printf("\n[LED]");
        break;
      case DBG_DISPLAY:
        printf("\n[DISP]");
        break;
      case DBG_NVM:
        printf("\n[NVM]");
        break;
      case DBG_FLASH:
        printf("\n[FLASH]");
        break;
      case DBG_NFC:
        printf("\n[NFC]");
        break;
      case DBG_OTHER:
        printf("\n[OTHER]");
        break;
    }
  }
  last_seen = module;
  
  va_list argp;
  va_start(argp, fmt);
  vprintf(fmt, argp);
  va_end(argp);
}
#endif

/* Redirect all hardware errors to our custom handler */

void NMI_Handler(void)
{
  hardware_error_handler();
}

void HardFault_Handler(void)
{
  hardware_error_handler();
}

void BusFault_Handler(void)
{
  hardware_error_handler();
}

// -----------------------------------------------------------------------------
//                          Static Function Definitions
// -----------------------------------------------------------------------------
static void em_cb(sl_power_manager_em_t from,
                  sl_power_manager_em_t to)
{
  (void) from;
  (void) to;
  /*
  if(to == SL_POWER_MANAGER_EM2)  {
    DPRINTF("++S++");
  } else {
    DPRINTF("--D--");
  }
  */

  // Check whether we need a timer to detect NFC events on devices with dubious pinouts
  if((nfcfd_hwval & 0x70) == 0x20 ||
     (nfcfd_hwval & 0x70) == 0x30) {
    switch(to) {
      case SL_POWER_MANAGER_EM2:
      case SL_POWER_MANAGER_EM3:
        sl_sleeptimer_start_periodic_timer_ms(
          &nfc_poll_timer_handle,
          200,
          nfc_poll_timer_cb, NULL, 0xFF, SL_SLEEPTIMER_NO_HIGH_PRECISION_HF_CLOCKS_REQUIRED_FLAG 
        );
        break;
      default:
        sl_sleeptimer_stop_timer(&nfc_poll_timer_handle);
        break;
    }
  }
}

static void hardware_error_handler(void)
{
  // Use watchdog to trigger a reboot in a second
  WDOG_Init_TypeDef wdogInit = WDOG_INIT_DEFAULT;
  wdogInit.perSel = wdogPeriod_1k;

  WDOGn_Init(WDOG0, &wdogInit);

  // Debug print (watchdog will make us reset if this should fail/hang)
  DPRINTF("** Caught an exception! **\n");
  DPRINTF("  IRQ num %d\n", SCB->ICSR & SCB_ICSR_VECTACTIVE_Msk);
  DPRINTF("  SHCSR %08x\n", SCB->SHCSR);
  DPRINTF("  CFSR %08x\n", SCB->CFSR);
  DPRINTF("  HFSR %08x\n", SCB->HFSR);
  DPRINTF("  DFSR %08x\n", SCB->DFSR);
  DPRINTF("  MMFAR %08x\n", SCB->MMFAR);
  DPRINTF("  BFAR %08x\n", SCB->BFAR);
  DPRINTF("  AFSR %08x\n", SCB->AFSR);

  // Wait for watchdog
  while(1);
}
