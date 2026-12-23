// -----------------------------------------------------------------------------
//                                   Includes
// -----------------------------------------------------------------------------
#include "oepl_hw_abstraction.h"
#include "oepl_led.h"
#include "oepl-proto.h"
#include "sl_sleeptimer.h"
#include <string.h>

// -----------------------------------------------------------------------------
//                              Configuration values
// -----------------------------------------------------------------------------
#ifndef LED_DEBUG_PRINT
#define LED_DEBUG_PRINT 1
#endif

// LED patterns from the AP: command 4 with a struct ledFlash, see
// https://github.com/OpenEPaperLink/OpenEPaperLink/wiki/Led-control
//
// Mode 1 plays up to three groups of flashes. Each group is 'count' flashes of
// one colour, starting 'speed' x 100 ms apart, followed by 'delay' x 100 ms.
// The three groups play 'repeats' + 1 times (255: until a new pattern or a
// button press). Each flash lasts 'flashDuration' ms (0: 0.5 ms, 15: the whole
// 'speed' period). Any other mode turns the LED off.
//
// The pattern runs on the sleeptimer, so it carries on while the tag sleeps
// and across check-ins. During a flash the CPU is in EM1 for the PWM.
#define LED_REPEAT_FOREVER 255
#define LED_MODE_FLASH     1

// -----------------------------------------------------------------------------
//                              Macros and Typedefs
// -----------------------------------------------------------------------------
#if LED_DEBUG_PRINT
#define DPRINTF(fmt_, ...) oepl_hw_debugprint(DBG_LED, (fmt_), ##__VA_ARGS__)
#else
#define DPRINTF(...)
#endif

// -----------------------------------------------------------------------------
//                          Static Function Declarations
// -----------------------------------------------------------------------------
static void led_timer_cb(sl_sleeptimer_timer_handle_t *handle, void *data);
static bool led_next(void);
static void led_schedule_us(uint32_t us);

// -----------------------------------------------------------------------------
//                                Static Variables
// -----------------------------------------------------------------------------
static struct ledFlash pattern;
static volatile bool active = false;
static bool led_on = false;       // the next timer expiry ends a flash
static uint8_t group = 0;         // 0..2
static uint8_t flash = 0;         // flash within the group
static uint8_t repeat = 0;        // completed rounds of the three groups
static sl_sleeptimer_timer_handle_t led_timer_handle;

// -----------------------------------------------------------------------------
//                          Public Function Definitions
// -----------------------------------------------------------------------------

bool oepl_led_flash_sequence(const uint8_t led_data[12])
{
  oepl_led_abort();

  DPRINTF("LED pattern: ");
  for(size_t i = 0; i < 12; i++) {
    DPRINTF("%02x", led_data[i]);
  }
  DPRINTF("\n");

  memcpy(&pattern, led_data, sizeof(pattern));
  if(pattern.mode != LED_MODE_FLASH) {
    DPRINTF("LED mode %d: off\n", pattern.mode);
    return false;
  }

  group = 0;
  flash = 0;
  repeat = 0;
  led_on = false;
  if(!led_next()) {
    DPRINTF("LED pattern has no flashes\n");
    return false;
  }

  active = true;
  // Start on the timer, so the first flash also runs from the timer callback
  led_schedule_us(1000);
  return true;
}

void oepl_led_abort(void)
{
  sl_sleeptimer_stop_timer(&led_timer_handle);
  if(active || led_on) {
    oepl_hw_set_led(0, false);
    DPRINTF("LED pattern stopped\n");
  }
  active = false;
  led_on = false;
}

bool oepl_led_is_active(void)
{
  return active;
}

// -----------------------------------------------------------------------------
//                          Static Function Definitions
// -----------------------------------------------------------------------------
static uint8_t group_color(uint8_t g)
{
  return g == 0 ? pattern.color1 : g == 1 ? pattern.color2 : pattern.color3;
}

static uint8_t group_count(uint8_t g)
{
  return g == 0 ? pattern.flashCount1 : g == 1 ? pattern.flashCount2 : pattern.flashCount3;
}

static uint32_t group_speed_ms(uint8_t g)
{
  return 100UL * (g == 0 ? pattern.flashSpeed1 : g == 1 ? pattern.flashSpeed2 : pattern.flashSpeed3);
}

static uint32_t group_delay_ms(uint8_t g)
{
  return 100UL * (g == 0 ? pattern.delay1 : g == 1 ? pattern.delay2 : pattern.delay3);
}

// 'On' time of one flash in µs: 0 is 0.5 ms, 15 is the whole 'speed' period
static uint32_t flash_on_us(uint8_t g)
{
  if(pattern.flashDuration == 0) {
    return 500;
  }
  if(pattern.flashDuration == 15) {
    uint32_t speed_ms = group_speed_ms(g);
    return speed_ms > 0 ? speed_ms * 1000 : 1000;
  }
  return pattern.flashDuration * 1000UL;
}

// Moves to the next flash to play (group/flash). Returns false when the
// pattern is done. Groups without flashes are skipped.
static bool led_next(void)
{
  for(uint8_t tries = 0; tries < 4; tries++) {
    if(flash < group_count(group)) {
      return true;
    }
    flash = 0;
    if(++group == 3) {
      group = 0;
      if(pattern.repeats != LED_REPEAT_FOREVER && ++repeat > pattern.repeats) {
        return false;
      }
    }
  }
  return false;
}

static void led_schedule_us(uint32_t us)
{
  uint64_t ticks = ((uint64_t)us * sl_sleeptimer_get_timer_frequency() + 500000) / 1000000;
  if(ticks == 0) {
    ticks = 1;
  }
  sl_sleeptimer_start_timer(&led_timer_handle, (uint32_t)ticks, led_timer_cb, NULL, 0,
                            SL_SLEEPTIMER_NO_HIGH_PRECISION_HF_CLOCKS_REQUIRED_FLAG);
}

static void led_timer_cb(sl_sleeptimer_timer_handle_t *handle, void *data)
{
  (void) handle;
  (void) data;

  if(!active) {
    return;
  }

  if(!led_on) {
    // Start the flash that led_next() selected
    uint32_t on_us = flash_on_us(group);
    oepl_hw_set_led(group_color(group), true);
    led_on = true;
    led_schedule_us(on_us);
    return;
  }

  // End of a flash. The next one starts 'speed' after the start of this one;
  // the last one of a group also waits the group's 'delay'.
  oepl_hw_set_led(0, false);
  led_on = false;

  uint32_t on_us = flash_on_us(group);
  uint32_t speed_us = group_speed_ms(group) * 1000;
  uint32_t wait_us = speed_us > on_us ? speed_us - on_us : 0;
  if(++flash == group_count(group)) {
    wait_us += group_delay_ms(group) * 1000;
  }

  if(!led_next()) {
    DPRINTF("LED pattern done\n");
    active = false;
    return;
  }
  led_schedule_us(wait_us);
}
