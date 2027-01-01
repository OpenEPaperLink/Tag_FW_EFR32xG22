/******************************************************************************
 * The OEPL2 tag: pairing, scanning for an access point, checking in, and
 * carrying out the AP's commands. This replaces Steven's OEPL1 application
 * (oepl_app.c) and radio state machine (oepl_radio.c, both still on main); the
 * display, drawing, storage, LED and hardware code are the same.
 *
 * Spec: OEPL2_Protocol spec/04-tag-behaviour.md (the whole life of a tag),
 * spec/05-checkin.md, spec/06-commands.md, spec/02-security.md.
 * Reference: the nRF52811 M3 tag's main2.cpp, step by step (start(),
 * pairStep(), scan(), checkin(), buildBody(), command(), runStep()). Its
 * timers and limits are kept as they are.
 *
 * Structure: blocking, like both reference tags. oepl_app_process() (called
 * from the main loop in boilerplate/main.c) does one step: a pairing attempt,
 * or a scan and/or check-in, and then sleeps until the next one. Sleeping is
 * the power manager's (EM2), woken by the sleep timer or a button.
 *
 * What is NOT here, on purpose (the first OEPL2 version carries over what the
 * firmware did, nothing more; spec/07 "Features are advertised, never
 * inferred", so the coordinator never sends these): REDRAW, MEASURE,
 * STORAGE, DIAG, NAME, LABEL, SETUP, SEGMENTS, BOOT_UPDATE, RF_WAKE, NFC
 * content, refresh modes.
 *****************************************************************************/
#include <stdio.h>
#include <string.h>

#include "em_device.h"
#include "em_rmu.h"
#include "rail.h"
#include "sl_rail_util_init.h"
#include "sl_sleeptimer.h"

#include "oepl_app.h"
#include "oepl_display.h"
#include "oepl_drawing_capi.h"  // DATATYPE_IMG_ZLIB_NO_HEADER
#include "oepl_hw_abstraction.h"
#include "oepl_nvm.h"
#include "oepl_radio.h"
#include "oepl-definitions.h"

#include "oepl2_defs.h"
#include "oepl2_crypto.h"
#include "oepl2_ident.h"
#include "oepl2_image.h"
#include "oepl2_ota.h"
#include "oepl2_led.h"
#include "oepl2_net.h"
#include "oepl2_store.h"

#define DPRINTF(...) oepl_hw_debugprint(DBG_APP, __VA_ARGS__)

// -----------------------------------------------------------------------------
//                       Timers and limits (spec/04, nRF tag)
// -----------------------------------------------------------------------------
static const uint8_t channels[4] = {OEPL2_CHANNEL_A, OEPL2_CHANNEL_B, OEPL2_CHANNEL_C, OEPL2_CHANNEL_D};

#define MAX_INTERVAL   1800             // spec/04 "Intervals are capped at 30 minutes"
#define MIN_INTERVAL   5
#define MISS_RETRY_S   30               // spec/04 "4. Fail-over": after a missed round, at most 30 s
#define FOLLOW_UP_S    5                // spec/04 "3. Check in": after a command, and after a button
#define SCAN_PERIOD_S  (24UL * 3600)    // spec/04 "2. Scan": every 24 hours
#ifndef BATT_PERIOD_S
#define BATT_PERIOD_S  (4UL * 3600)     // spec/04 "6. Battery": every 4 hours
#endif
#define NOSIG_S        1800UL           // spec/04 "5.": no check-in for 30 minutes: the no-signal icon
#define PS_UNPAIRED_S  (24UL * 3600)    // spec/04 "5.": unpaired for 24 h: power-save
#define PS_NOAP_S      (7UL * 24 * 3600) // spec/04 "5.": paired, no AP for a week: power-save
#define BATT_LOW_MV    2450             // the low-battery flag (as the nRF tag and OEPL1)
// The low-battery guard (spec/04 "6. Battery"), with the radio on, as the
// nRF52811 tag (main2.cpp): below LOAD_UPDATE_MV no firmware updates (CHECKIN
// TLV 08 state 1), below LOAD_EMPTY_MV empty (state 2): one last check-in,
// then no radio, display or flash until LOAD_REVIVE_MV, measured once a day.
// Empty is 2100 mV here (the nRF tag: 2000): the 2.9" SSD panel stops
// refreshing below about 1.95 V, and a refresh draws more than this
// measurement with only the receiver on (firmware/oepl2/README.md).
#ifndef LOAD_UPDATE_MV
#define LOAD_UPDATE_MV 2200
#endif
#ifndef LOAD_EMPTY_MV
#define LOAD_EMPTY_MV  2100
#endif
#define LOAD_REVIVE_MV 2200
#ifndef EMPTY_SLEEP_MS
#define EMPTY_SLEEP_MS (24UL * 3600 * 1000)
#endif

// CHECKIN TLVs still to send (spec/05: "only the TLVs the AP has not had yet")
enum { P_CAPS = 1, P_WAKE = 2, P_BATT = 4, P_FW = 8, P_ALL = 15 };

// spec/05 TLV 05: wake reasons and reset reasons
enum { WAKE_TIMER = 0, WAKE_RF = 1, WAKE_GPIO = 2, WAKE_NFC = 3, WAKE_BOOT = 0xFF };
enum { RESET_POWER_ON = 0, RESET_WATCHDOG = 1, RESET_SOFTWARE = 2 };

// -----------------------------------------------------------------------------
//                                    State
// -----------------------------------------------------------------------------
// Everything in RAM survives between check-ins (the chip sleeps in EM2), as on
// the nRF tag: one struct, documented field by field.
static struct {
  bool paired;          // a key record exists
  bool have_ap;         // an AP was found by a scan (or USE_AP)
  bool ident_pending;   // send the identify packet before the next check-in
  bool show_paired;     // show "paired" (the AP Found screen) after the next answered check-in
  bool no_signal;       // the no-signal icon is on the screen

  uint8_t channel;      // our AP's channel
  uint8_t ap[8];        // our AP's MAC, air order
  uint8_t ka[16];       // our key with that AP (spec/02: Ka = AES(Kt, "OEPL2AP" 00 | apMac))
  int8_t ap_score;      // its round trip: the weaker of the two directions (dBm)
  int8_t rssi;          // how we hear the AP (dBm)
  uint8_t lqi;
  int8_t ap_rssi;       // how the AP hears us
  uint8_t misses;       // failed check-in rounds in a row
  uint8_t no_ap;        // scans in a row without an AP

  // pairing
  char code[OEPL2_CODE_CHARS];
  uint8_t kp[16];       // pairing key, from the code
  uint8_t locked_ch;    // a coordinator answered JOIN_WAIT on this channel: poll only there
  uint16_t locked_cycles;
  uint16_t cycles;      // JOIN rounds so far
  uint8_t join_rejects; // JOIN_ACCEPTs that didn't verify (a wrong code typed): sent in JOIN_REQ

  uint16_t interval;    // check-in interval (s); 0: check in again at once
  uint16_t soon;        // a one-time shorter interval (s), 0: none
  bool interval_now;    // check in again at once (after an image: report it)
  uint32_t last_contact, unpaired_since, scan_at, batt_at;  // uptime, seconds

  // What the next CHECKIN reports (spec/05)
  uint8_t flags;        // OEPL2_CI_*
  uint8_t pend;         // P_*
  uint16_t ack_seq;     // the last command carried out
  bool sent_valid;      // what the AP was told last is known:
  uint16_t interval_sent, ack_sent;
  int8_t rssi_sent;
  uint8_t wake, reset_reason, button;
  uint16_t battery;     // mV
  int8_t temp;          // degrees C
  bool low_batt;
  uint16_t loaded;      // mV with the radio on (TLV 08)
  uint8_t supply;       // OEPL2_POWER_*: what the tag makes of it (TLV 08)

  // Images (spec/08): the newest valid OEPL2 image in Steven's image slots is
  // the one on the screen, so no record of its own is needed.
  uint32_t image_id;    // on the screen; 0: none
  uint32_t image_sent;  // what CHECKIN TLV 12 told the AP last
  uint32_t render_done; // just drawn: TLV 06 once; 0xFFFFFFFF: nothing to report
  bool redraw_after_boot; // the boot screen covered the image: draw it again

  // Firmware update (spec/10): 1 = staged and checked, report flag 10 first;
  // 2 = reported, apply after the next answered check-in
  uint8_t ota_pending;
} S;

static oepl2_keyrec_t key;

// True while the app's own code runs and may sleep: oepl_app_process(), and
// the battery check at start (see oepl_app_is_event_pending())
static bool in_process;

static void image_forget_all(void);  // (Images, below)

// Set by the button interrupt (Steven's GPIO callback), read by the sleep
static volatile uint32_t wake_events;
#define WAKE_EV_BUTTON1 (1 << 0)
#define WAKE_EV_BUTTON2 (1 << 1)
#define WAKE_EV_GPIO    (1 << 2)
#define WAKE_EV_NFC     (1 << 3)

// -----------------------------------------------------------------------------
//                                    Time
// -----------------------------------------------------------------------------
// Milliseconds since boot, from the 64-bit sleep timer count
static uint64_t up_ms(void)
{
  uint64_t ms = 0;
  sl_sleeptimer_tick64_to_ms(sl_sleeptimer_get_tick_count64(), &ms);
  return ms;
}

// Seconds since boot (no wrap in practice)
static uint32_t up(void)
{
  return (uint32_t)(up_ms() / 1000);
}

static bool due(uint32_t at)
{
  return (int32_t)(up() - at) >= 0;
}

// -----------------------------------------------------------------------------
//                           Buttons and other wakes
// -----------------------------------------------------------------------------
// Steven's GPIO callback (oepl_hw_init_gpio()), in interrupt context
static void gpio_handler(oepl_hw_gpio_channel_t button, oepl_hw_gpio_event_t event)
{
  (void)event;
  switch(button) {
    case BUTTON_1: wake_events |= WAKE_EV_BUTTON1; break;
    case BUTTON_2: wake_events |= WAKE_EV_BUTTON2; break;
    case GENERIC_GPIO: wake_events |= WAKE_EV_GPIO; break;
    case NFC_WAKE: wake_events |= WAKE_EV_NFC; break;
  }
}

/**************************************************************************//**
 * A wake that is not the timer (spec/04 "3. Check in"): report it in TLV 05
 * at a check-in 5 s later. Debounced: wakes during those 5 s don't add
 * check-ins; the first reason (and button) is the one reported.
 * Returns whether this was a new wake (false: none, or one inside the 5 s).
 * The OEPL1 firmware also showed a stored "button" image here; OEPL2 has no
 * way to deliver such images, so that part has nothing to do.
 *****************************************************************************/
static bool woken(void)
{
  static uint32_t burst_until;
  uint32_t ev = wake_events;
  wake_events = 0;
  if(!ev || (int32_t)(up() - burst_until) < 0) {
    return false;
  }
  burst_until = up() + FOLLOW_UP_S;
  if(ev & (WAKE_EV_BUTTON1 | WAKE_EV_BUTTON2 | WAKE_EV_GPIO)) {
    S.wake = WAKE_GPIO;
    S.button = (ev & WAKE_EV_BUTTON1) ? 1 : (ev & WAKE_EV_BUTTON2) ? 2 : 0;
  } else {
    S.wake = WAKE_NFC;
    S.button = 0;
  }
  DPRINTF("OEPL2: woken (reason %d, button %d)\n", S.wake, S.button);
  oepl2_led_user();  // a press, or a phone, ends a pattern that asks for it (spec/06)
  S.pend |= P_WAKE;
  S.soon = FOLLOW_UP_S;
  S.no_ap = 0;
  S.cycles = 0;
  return true;
}

// Sleep until the next step, or until a new wake (a button, the NFC field).
// A wake that woken() doesn't count (inside the 5 s after the last one: a
// button's bounce and release, a phone's field switching) sleeps on for the
// rest of the time: it used to end the sleep, so the next step (a check-in)
// came at once, one for every such edge.
static void app_sleep(uint32_t ms)
{
  DPRINTF("OEPL2: sleep %lu ms\n", (unsigned long)ms);
  uint64_t end = up_ms() + ms;
  for(;;) {
    oepl2_sleep_ms_or(ms, &wake_events);
    if(!wake_events) {
      if(!(S.pend & P_WAKE)) {
        S.wake = WAKE_TIMER;  // a press the AP hasn't heard of yet is kept
      }
      return;
    }
    if(woken()) {
      return;
    }
    uint64_t now = up_ms();
    if(now >= end) {
      return;
    }
    ms = (uint32_t)(end - now);
  }
}

// -----------------------------------------------------------------------------
//                                Measurements
// -----------------------------------------------------------------------------
// The supply with the receiver on (a few mA): what a weak battery shows
// while the tag works, where at rest it may still look fine
static uint16_t read_loaded(void)
{
  uint16_t mv = 0;
  oepl2_net_radio_on(S.channel ? S.channel : channels[0]);
  oepl2_sleep_ms(3);
  oepl_hw_get_voltage(&mv, true);
  oepl2_net_radio_off();
  return mv;
}

// Battery and temperature with Steven's code, and the supply with the radio
// on; reported in CHECKIN TLVs 10 and 08 (spec/04 "6. Battery": at boot and
// every 4 hours).
static void measure(void)
{
  uint16_t mv = 0;
  int8_t t = 0;
  oepl_hw_get_voltage(&mv, true);
  oepl_hw_get_temperature(&t);
  S.battery = mv;
  S.temp = t;
  S.low_batt = mv < BATT_LOW_MV;
  S.loaded = read_loaded();
  if(S.loaded < LOAD_EMPTY_MV) {  // twice, or it was only a dip
    oepl2_sleep_ms(500);
    S.loaded = read_loaded();
  }
  S.supply = S.loaded < LOAD_EMPTY_MV ? OEPL2_POWER_EMPTY
           : S.loaded < LOAD_UPDATE_MV ? OEPL2_POWER_NO_OTA : OEPL2_POWER_NORMAL;
  S.batt_at = up() + BATT_PERIOD_S;
  S.pend |= P_BATT;
  DPRINTF("OEPL2: battery %u mV, %u mV with the radio on, %d C\n", mv, S.loaded, t);
}

// Empty (spec/04 "6. Battery"): no radio, display or flash; once a day a
// look at the supply, and a restart once it is back. Without this an empty
// battery makes the tag start over and over.
static void wait_for_battery(void)
{
  printf("OEPL2: the battery is empty: radio, display and flash stay off\n");
  do {
    oepl2_sleep_ms(EMPTY_SLEEP_MS);
  } while(read_loaded() < LOAD_REVIVE_MV);
  oepl_hw_reboot();
}

// -----------------------------------------------------------------------------
//                                   Pairing
// -----------------------------------------------------------------------------
// spec/02 "Pairing code and KDF": 15 random letters from 24 (no l and o), and
// a check letter (Luhn mod 24) that lets the coordinator catch typing errors.
static const char alphabet[] = "abcdefghijkmnpqrstuvwxyz";

static int alpha_index(char c)
{
  return (int)(strchr(alphabet, c) - alphabet);
}

static char luhn_check(const char* s, int n)
{
  int factor = 2, sum = 0;
  while(n--) {
    int add = factor * alpha_index(s[n]);
    factor = 3 - factor;
    sum = (sum + add / 24 + add % 24) % 24;
  }
  return alphabet[(24 - sum) % 24];
}

// Random letters from the radio's entropy source (RAIL_GetRadioEntropy, as
// oepl_radio_init() uses it); bytes of 240 and up are dropped so every letter
// is equally likely.
static void make_code(char code[OEPL2_CODE_CHARS])
{
  RAIL_Handle_t rail = sl_rail_util_get_handle(SL_RAIL_UTIL_HANDLE_INST0);
  for(int n = 0; n < 15;) {
    uint8_t r;
    if(RAIL_GetRadioEntropy(rail, &r, 1) == 1 && r < 240) {
      code[n++] = alphabet[r % 24];
    }
  }
  code[15] = luhn_check(code, 15);
}

/**************************************************************************//**
 * One JOIN_REQ on channel ch and a 30 ms listen (spec/04 "1. Unpaired").
 * Returns 0: nobody answered, 1: a coordinator waits for the code here
 * (JOIN_WAIT, or an accept that didn't verify), 2: paired.
 *****************************************************************************/
static int join_attempt(uint8_t ch)
{
  oepl2_frame_t f;
  uint16_t w, h;
  uint8_t turns, planes;
  oepl2_ident_picture(&w, &h, &turns, &planes);

  oepl2_net_radio_on(ch);
  oepl2_net_send_join_req(oepl_hw_get_hwid(), OEPL2_FW_VERSION, w, h, oepl2_ident_colors(), S.join_rejects);
  uint32_t t = oepl2_ms();
  while(oepl2_net_receive(&f, t, 30)) {
    if(f.type == OEPL2_MSG_JOIN_WAIT) {
      DPRINTF("OEPL2 join: a coordinator on channel %d waits for the code\n", ch);
      return 1;
    }
    if(f.type != OEPL2_MSG_JOIN_ACCEPT) {
      continue;
    }
    // JOIN_ACCEPT: Kt(16) netId(8) channel interval(2) rsv, sealed under Kp.
    // An accept that doesn't verify means the user typed another tag's code
    // (or a typo): count it, so the coordinator sees it and asks again.
    if(!oepl2_net_open(&f, S.kp, OEPL2_KEYID_PAIR) || f.len < 27) {
      S.join_rejects++;
      DPRINTF("OEPL2 join: an accept that doesn't verify (wrong code entered?)\n");
      return 1;
    }
    memset(&key, 0, sizeof(key));
    memcpy(key.kt, f.body, 16);
    memcpy(key.net_id, &f.body[16], 8);
    key.channel = f.body[24];
    key.interval = oepl2_rd16(&f.body[25]);
    if(!oepl2_store_put_key(&key)) {
      DPRINTF("OEPL2 join: storing the key failed\n");
      return 1;
    }
    // The pairing code is used up (spec/02: a new pairing shows a new code)
    oepl2_store_forget_code();
    return 2;
  }
  return 0;
}

// From now on the tag is paired: start checking in
static void start_run(void)
{
  S.paired = true;
  S.channel = key.channel;
  S.interval = key.interval ? key.interval : 30;
  S.last_contact = up();
}

// Power-save (spec/04 "5."): the radio stays off. Steven's deep sleep (EM4)
// does exactly that; only a button, the NFC field or a power cycle wakes it,
// and every wake from EM4 is a reboot (the spec's "only a reboot ends it").
static void power_save(void)
{
  DPRINTF("OEPL2: no network for too long, sleeping\n");
  oepl2_led_stop(OEPL2_LED_SAVING);
  oepl2_net_radio_off();
  oepl_display_show_infoscreen(INFOSCREEN_DEEPSLEEP);
  oepl_hw_enter_deepsleep();
  while(1) {
    oepl2_sleep_ms(1000);  // until the deep sleep takes over
  }
}

/**************************************************************************//**
 * One round of pairing (spec/04 "1. Unpaired"), as the nRF tag's pairStep():
 * JOIN_REQ on every channel; once a coordinator has answered on one, only
 * there, every 3 s (for 10 minutes). Returns the time until the next round.
 *****************************************************************************/
static uint32_t pair_step(void)
{
  int r = 0;
  if(S.locked_ch) {
    r = join_attempt(S.locked_ch);
    if(r != 2 && ++S.locked_cycles > 200) {
      S.locked_ch = 0;  // 10 minutes without the code: back to all channels
    }
  } else {
    for(int i = 0; i < 4 && !r; i++) {
      r = join_attempt(channels[i]);
      if(r == 1) {
        S.locked_ch = channels[i];
        S.locked_cycles = 0;
      }
    }
  }
  oepl2_net_radio_off();

  if(r == 2) {
    DPRINTF("OEPL2 join: PAIRED, channel %d, interval %d s\n", key.channel, key.interval);
    // Images stored before this pairing are not this network's (image ids
    // are only unique per network): the newest valid slot must be ours.
    image_forget_all();
    start_run();
    S.flags |= OEPL2_CI_PAIRED;
    // spec/04 step 4: the screen comes after the first check-in has been
    // answered; until then the pairing code stays on the screen.
    S.show_paired = true;
    S.pend = P_ALL;
    memset(S.code, 0, sizeof(S.code));
    memset(S.kp, 0, sizeof(S.kp));
    return 0;
  }
  S.cycles++;
  if(due(S.unpaired_since + PS_UNPAIRED_S)) {
    power_save();
  }
  // 3 s on a coordinator's channel; else 10 s, after 10 minutes 1 min, after
  // 70 minutes 10 min (the nRF tag's back-off)
  return S.locked_ch ? 3000 : S.cycles < 60 ? 10000 : S.cycles < 120 ? 60000 : 600000;
}

// -----------------------------------------------------------------------------
//                                 Scanning
// -----------------------------------------------------------------------------
/**************************************************************************//**
 * DISCOVER on every channel, 60 ms each (spec/04 "2. Scan"). Each AP_HERE is
 * verified with Ka for the AP that sent it (an AP without our key can't
 * answer), and the AP with the best round trip wins: the weaker of how we
 * hear it and how it hears us. A periodic or commanded scan moves only for an
 * AP at least 3 dB better. The channel used is the one the AP announces.
 *****************************************************************************/
static bool scan(void)
{
  oepl2_frame_t f;
  uint8_t ka[16], best_ka[16], best_ap[8], best_ch = 0, best_lqi = 0;
  int8_t best = -128;

  for(int i = 0; i < 4; i++) {
    oepl2_net_radio_on(channels[i]);
    uint32_t ctr = oepl2_net_send_discover(), t = oepl2_ms();
    while(oepl2_net_receive(&f, t, 60)) {
      if(f.type != OEPL2_MSG_AP_HERE) {
        continue;
      }
      // AP_HERE: echoCtr(4) channel apRssi apLqi nTags
      oepl2_derive_ka(key.kt, f.src, ka);
      if(!oepl2_net_open(&f, ka, OEPL2_KEYID_TAG) || f.len < 7 || oepl2_rd32(f.body) != ctr) {
        continue;
      }
      int8_t there = (int8_t)f.body[5], score = there < f.rssi ? there : f.rssi;
      DPRINTF("OEPL2 scan: AP on channel %d, we hear %d dBm, it hears %d dBm\n", f.body[4], f.rssi, there);
      if(score <= best) {
        continue;
      }
      best = score;
      best_ch = f.body[4];
      best_lqi = f.lqi;
      memcpy(best_ap, f.src, 8);
      memcpy(best_ka, ka, 16);
    }
  }
  oepl2_net_radio_off();
  if(!best_ch) {
    return false;
  }

  if(S.have_ap && memcmp(best_ap, S.ap, 8) == 0) {
    S.ap_score = best;
  } else if(!S.have_ap || best >= S.ap_score + 3) {
    memcpy(S.ap, best_ap, 8);
    memcpy(S.ka, best_ka, 16);
    S.ap_score = best;
    S.channel = best_ch;
    S.lqi = best_lqi;
    S.ident_pending = true;  // spec/07: identify after choosing a new AP
    if(key.channel != best_ch) {
      key.channel = best_ch;  // for the next boot
      oepl2_store_put_key(&key);
    }
  }
  DPRINTF("OEPL2 scan: AP on channel %d, round trip %d dBm\n", S.channel, S.ap_score);
  return true;
}

// -----------------------------------------------------------------------------
//                                   Images
// -----------------------------------------------------------------------------
// Images go into Steven's image slots (oepl_nvm.c, 16 KB each in the external
// flash), with his metadata record. OEPL2 has no MD5: the record's 64-bit
// "md5" field, which the display code only compares, holds the OEPL2 image
// id. The newest valid slot of type CUSTOM_IMAGE_NOCUSTOM is the image on
// the screen.

static size_t image_slot;  // the slot being filled by image_sink()

static bool image_sink(size_t offset, const uint8_t* data, size_t len)
{
  return oepl_nvm_write_image_bytes(image_slot, offset, data, len) == NVM_SUCCESS;
}

// The image on the screen after a reboot: the newest valid OEPL2 image
static void image_find(void)
{
  size_t idx, seq;
  oepl_stored_image_hdr_t meta;
  S.image_id = 0;
  if(oepl_nvm_get_image_by_type(CUSTOM_IMAGE_NOCUSTOM, &idx, &seq) == NVM_SUCCESS
     && oepl_nvm_read_image_metadata(idx, &meta) == NVM_SUCCESS && meta.is_valid) {
    S.image_id = (uint32_t)meta.md5;
  }
}

// Erase every stored image (as Steven's CMD_ERASE_EEPROM_IMAGES): an unpaired
// tag keeps none, so an image from before (another network, or the OEPL1
// firmware) is never taken for an OEPL2 image id.
static void image_forget_all(void)
{
  size_t num, size;
  if(oepl_nvm_get_num_img_slots(&num, &size) == NVM_SUCCESS) {
    for(size_t i = 0; i < num; i++) {
      oepl_stored_image_hdr_t meta;
      if(oepl_nvm_read_image_metadata(i, &meta) == NVM_SUCCESS) {
        oepl_nvm_erase_image(i);
      }
    }
  }
  S.image_id = 0;
}

// Draw the stored image (with the no-signal icon if it applies)
static void image_draw(void)
{
  size_t idx, seq;
  if(oepl_nvm_get_image_by_type(CUSTOM_IMAGE_NOCUSTOM, &idx, &seq) == NVM_SUCCESS) {
    oepl_display_set_overlay(ICON_NOT_CONNECTED, S.no_signal);
    oepl_display_show_image(idx);
    S.show_paired = false;
    S.redraw_after_boot = false;
  }
}

/**************************************************************************//**
 * Firmware (IMAGE type F1, spec/10): refused on a low battery (an update that
 * loses power halfway may leave the tag for a programmer), fetched into the
 * bootloader's slot, checked (oepl2_ota_check()). Accepted: the next check-in
 * says so (flag 10) and acknowledges the command, then the tag applies it.
 * Same build and version: acknowledged only. Anything else: flag 20.
 *****************************************************************************/
static void do_firmware(const oepl2_image_req_t* r, uint16_t seq)
{
  if(S.low_batt || S.supply != OEPL2_POWER_NORMAL) {
    DPRINTF("OEPL2 ota: refused, the battery is low\n");
    S.ack_seq = seq;
    S.flags |= OEPL2_CI_OTA_REJECT;
    S.soon = 1;
    return;
  }
  oepl2_net_radio_on(S.channel);
  bool ok = oepl2_ota_fetch(r, S.ap, S.ka);
  oepl2_net_radio_off();
  if(!ok) {
    S.flags |= OEPL2_CI_XFER_FAIL;
    S.soon = 10;
    return;
  }
  S.ack_seq = seq;
  oepl2_ota_result_t c = oepl2_ota_check((r->flags & OEPL2_IMG_FORCE) != 0);
  DPRINTF("OEPL2 ota: check %d\n", c);
  if(c == OEPL2_OTA_OK) {
    S.flags |= OEPL2_CI_OTA_APPLY;
    S.ota_pending = 1;
  } else if(c != OEPL2_OTA_SAME) {
    S.flags |= OEPL2_CI_OTA_REJECT;
    oepl_fwu_erase();
  }
  S.interval_now = true;  // report it at once
}

/**************************************************************************//**
 * IMAGE (spec/06 command 1, spec/08): `id(4) size(4) type flags [options]`.
 * Raw 1bpp (0x20) and 2bpp (0x21) pictures, and zlib (0x30) on two-plane
 * panels, are what this firmware takes (identify TLV 06); they are fetched
 * into a free slot, marked valid, drawn
 * (unless flag 02), and the older images are dropped. An image already on
 * the screen is only acknowledged (the confirming check-in was lost).
 * After the image the tag checks in at once with TLV 06 and 12.
 *****************************************************************************/
static void do_image(const uint8_t* body, uint8_t n)
{
  uint16_t seq = oepl2_rd16(&body[6]);
  oepl2_image_req_t r;
  if(n < 21) {
    return;
  }
  r.id = oepl2_rd32(&body[11]);
  r.size = oepl2_rd32(&body[15]);
  r.type = body[19];
  r.flags = body[20];
  DPRINTF("OEPL2 cmd: image %lu, type %02x, %lu bytes, flags %02x\n", (unsigned long)r.id, r.type,
          (unsigned long)r.size, r.flags);

  if(r.type == OEPL2_DT_FW) {
    do_firmware(&r, seq);
    return;
  }

  if(r.id && r.id == S.image_id) {
    S.ack_seq = seq;
    return;
  }
  size_t slots, slot_size;
  oepl_nvm_get_num_img_slots(&slots, &slot_size);
  // zlib only where it was announced (two planes), and at least the 4-byte
  // length and the 2-byte zlib header
  uint16_t w, h;
  uint8_t turns, planes;
  oepl2_ident_picture(&w, &h, &turns, &planes);
  bool zlib = r.type == OEPL2_DT_ZLIB && planes == 2 && r.size > 6;
  if((r.type != OEPL2_DT_RAW_1BPP && r.type != OEPL2_DT_RAW_2BPP && !zlib) || !r.size || r.size > slot_size || !r.id) {
    DPRINTF("OEPL2 img: type/size not supported\n");
    S.flags |= OEPL2_CI_XFER_FAIL;
    S.soon = 10;
    return;
  }

  // A slot, as Steven's app finds one (it erases the slot it hands out)
  if(oepl_nvm_get_free_image_slot(&image_slot, CUSTOM_IMAGE_NOCUSTOM) != NVM_SUCCESS) {
    S.flags |= OEPL2_CI_XFER_FAIL;
    S.soon = 10;
    return;
  }
  oepl_stored_image_hdr_t meta;
  memset(&meta, 0, sizeof(meta));
  meta.md5 = r.id;
  meta.size = r.size;
  // OEPL2 0x20/0x21 = OEPL1 DATATYPE_IMG_RAW_1BPP/2BPP: the same buffer. OEPL2
  // zlib is not OEPL1's (no image header): it gets its own value.
  meta.image_format = zlib ? DATATYPE_IMG_ZLIB_NO_HEADER : r.type;
  meta.image_type = CUSTOM_IMAGE_NOCUSTOM;
  meta.is_valid = false;
  oepl_nvm_write_image_metadata(image_slot, &meta);

  oepl2_net_radio_on(S.channel);
  bool ok = oepl2_image_fetch(&r, S.ap, S.ka, image_sink);
  oepl2_net_radio_off();
  if(!ok) {
    oepl_nvm_erase_image(image_slot);
    S.flags |= OEPL2_CI_XFER_FAIL;  // spec/08: the coordinator offers it again
    S.soon = 10;                    // not at once: the same command would come straight back
    return;
  }
  meta.is_valid = true;
  oepl_nvm_write_image_metadata(image_slot, &meta);
  oepl_nvm_erase_image_cache(CUSTOM_IMAGE_NOCUSTOM);  // only the newest stays
  S.image_id = r.id;
  S.ack_seq = seq;
  if(!(r.flags & OEPL2_IMG_NO_DRAW)) {
    image_draw();
    S.render_done = r.id;
  }
  S.interval_now = true;
}

// -----------------------------------------------------------------------------
//                                 Checking in
// -----------------------------------------------------------------------------
static uint8_t* tlv(uint8_t* p, uint8_t type, uint8_t len, const void* v)
{
  *p++ = type;
  *p++ = len;
  memcpy(p, v, len);
  return p + len;
}

/**************************************************************************//**
 * The CHECKIN body (spec/05): the flags, then only what the AP has not had
 * yet. A TLV counts as delivered when the check-in carrying it got an
 * answer; until then the next check-in carries it again.
 *****************************************************************************/
static uint8_t build_body(uint8_t* b, bool* with_rssi)
{
  uint8_t* p = b;
  uint8_t t[4];

  *p++ = S.flags | (S.low_batt ? OEPL2_CI_LOW_BATT : 0);

  // 02: the interval we run with: after boot, and when it changed
  if(!S.sent_valid || S.interval != S.interval_sent) {
    oepl2_wr16(t, S.interval);
    p = tlv(p, OEPL2_CI_TLV_INTERVAL, 2, t);
  }
  // 04: capabilities, after boot: 01 battery voltage from a gauge (measured)
  if(S.pend & P_CAPS) {
    t[0] = 0x01;
    p = tlv(p, OEPL2_CI_TLV_CAPS, 1, t);
  }
  // 05: wake reason, reset reason and button
  if(S.pend & P_WAKE) {
    t[0] = S.wake;
    t[1] = S.reset_reason;
    t[2] = S.button;
    p = tlv(p, OEPL2_CI_TLV_WAKE, S.wake == WAKE_GPIO ? 3 : 2, t);
  }
  // 06: the image just drawn, once
  if(S.render_done != 0xFFFFFFFF) {
    p = tlv(p, OEPL2_CI_TLV_RENDER_DONE, 4, &S.render_done);
  }
  // 0A: the LED pattern's state, when it changed (not after a boot: a boot
  // means off, spec/05)
  bool led_changed = oepl2_led_state_changed();
  if(led_changed) {
    t[0] = oepl2_led_state();
    p = tlv(p, OEPL2_CI_TLV_LED, 1, t);
  }
  // 10: battery and temperature, and 08: the supply with the radio on and
  // what the tag makes of it, after each measurement
  if(S.pend & P_BATT) {
    oepl2_wr16(t, S.battery);
    t[2] = (uint8_t)S.temp;
    p = tlv(p, OEPL2_CI_TLV_BATTERY, 3, t);
    oepl2_wr16(t, S.loaded);
    t[2] = S.supply;
    p = tlv(p, OEPL2_CI_TLV_POWER, 3, t);
  }
  // 11: how we hear the AP: after boot, and when it moved by 3 dB or more
  int d = S.rssi - S.rssi_sent;
  *with_rssi = !S.sent_valid || d >= 3 || d <= -3;
  if(*with_rssi) {
    t[0] = (uint8_t)S.rssi;
    t[1] = S.lqi;
    p = tlv(p, OEPL2_CI_TLV_SIGNAL, 2, t);
  }
  // 12: the image stored (= on the screen): after boot and when it changes
  if(!S.sent_valid || S.image_id != S.image_sent) {
    p = tlv(p, OEPL2_CI_TLV_IMAGE, 4, &S.image_id);
  }
  // 13: firmware version, after boot
  if(S.pend & P_FW) {
    oepl2_wr16(t, OEPL2_FW_VERSION);
    p = tlv(p, OEPL2_CI_TLV_FW, 2, t);
  }
  // 14: the last command carried out, when it changed (the AP then drops it)
  if(!S.sent_valid || S.ack_seq != S.ack_sent) {
    oepl2_wr16(t, S.ack_seq);
    p = tlv(p, OEPL2_CI_TLV_ACK, 2, t);
  }
  return (uint8_t)(p - b);
}

/**************************************************************************//**
 * Carry out the command in a REPLY (spec/06). body: echoCtr(4) interval(2)
 * cmdSeq(2) apRssi apLqi cmd args...
 * A command is carried out once only (by cmdSeq), then acknowledged in the
 * next check-in's TLV 14. Commands this firmware doesn't take are not
 * acknowledged: the coordinator only sends what the identify packet offers.
 *****************************************************************************/
static void command(const uint8_t* body, uint8_t n)
{
  uint16_t seq = oepl2_rd16(&body[6]);
  uint8_t cmd = body[10];
  const uint8_t* a = &body[11];

  if(cmd == OEPL2_CMD_IMAGE) {
    do_image(body, n);  // idempotent: no cmdSeq check (spec/06 "Once only")
    return;
  }
  if(!cmd || (seq && seq == S.ack_seq)) {
    return;  // nothing, or carried out already
  }
  DPRINTF("OEPL2 cmd: %d (seq %d)\n", cmd, seq);
  switch(cmd) {
    case OEPL2_CMD_UNPAIR:
      // Forget the key and the code: the next start shows a new code.
      // (UNPAIR can't be acknowledged across the reset; the AP drops it once sent.)
      oepl2_store_forget();
      oepl_hw_reboot();
      break;
    case OEPL2_CMD_REBOOT:
      oepl_hw_reboot();
      break;
    case OEPL2_CMD_CHANNEL:
      // ch: move to this channel (spec/06 says the coordinator doesn't use it)
      if(n >= 12 && a[0] >= 11 && a[0] <= 26) {
        key.channel = S.channel = a[0];
        oepl2_store_put_key(&key);
        S.have_ap = false;
      }
      break;
    case OEPL2_CMD_USE_AP:
      // apMac(8) channel: move to another AP, and identify there
      if(n >= 20 && a[8] >= 11 && a[8] <= 26) {
        memcpy(S.ap, a, 8);
        oepl2_derive_ka(key.kt, S.ap, S.ka);
        S.channel = a[8];
        S.ident_pending = true;
      }
      break;
    case OEPL2_CMD_IDENTIFY:
      S.ident_pending = true;
      break;
    case OEPL2_CMD_SCAN:
      S.scan_at = up();
      break;
    case OEPL2_CMD_LED:
      // time(2) flash*n (spec/06 "LED patterns"); identify TLV 11 offers it
      // when the tag has an LED. A low battery refuses a pattern.
      if(S.low_batt) {
        oepl2_led_refuse();
      } else {
        oepl2_led_command(a, (uint8_t)(n - 11));
      }
      break;
    default:
      DPRINTF("OEPL2 cmd: %d not supported, not acknowledged\n", cmd);
      return;
  }
  S.ack_seq = seq;
  S.soon = FOLLOW_UP_S;  // spec/04: after a command, check in again after 5 s
}

/**************************************************************************//**
 * One check-in round (spec/04 "3. Check in", spec/05 "ACK or REPLY"): up to 3
 * attempts. Each seals a CHECKIN with only the new TLVs, sends it and waits
 * 40 ms for the AP's ACK (plain, its 8-byte token must match the one sealing
 * gave us) or REPLY (sealed, echoing our counter).
 *****************************************************************************/
static bool checkin(void)
{
  oepl2_frame_t f;
  uint8_t body[64], token[8];

  oepl2_net_radio_on(S.channel);
  for(int attempt = 0; attempt < 3; attempt++) {
    bool with_rssi;
    uint8_t n = build_body(body, &with_rssi), got = 0;
    uint32_t ctr = oepl2_net_seal(OEPL2_MSG_CHECKIN, S.ap, S.ka, OEPL2_KEYID_TAG, body, n, token);
    bool sent = oepl2_net_send_sealed();
    uint32_t t = oepl2_ms();
    while(!got && oepl2_net_receive(&f, t, 40)) {
      if(memcmp(f.src, S.ap, 8) != 0) {
        continue;
      }
      // ACK: token(8) apRssi
      if(f.type == OEPL2_MSG_ACK && f.len >= 8 && memcmp(f.body, token, 8) == 0) {
        got = 2;
      }
      // REPLY: echoCtr(4) interval(2) cmdSeq(2) apRssi apLqi cmd args...
      if(f.type == OEPL2_MSG_REPLY && oepl2_net_open(&f, S.ka, OEPL2_KEYID_TAG) && f.len >= 11
         && oepl2_rd32(f.body) == ctr) {
        got = 1;
      }
    }
    if(!got) {
      DPRINTF("OEPL2 ci: %s (counter %08lx)\n", sent ? "no answer" : "channel busy", (unsigned long)ctr);
      continue;
    }

    // The AP has everything this check-in carried
    if(with_rssi) {
      S.rssi_sent = S.rssi;
    }
    S.rssi = f.rssi;
    S.lqi = f.lqi;
    S.last_contact = up();
    S.interval_sent = S.interval;
    S.ack_sent = S.ack_seq;
    S.pend = 0;
    oepl2_led_state_sent();
    S.image_sent = S.image_id;
    S.render_done = 0xFFFFFFFF;
    S.sent_valid = true;
    S.flags = 0;
    DPRINTF("OEPL2 ci: %s, attempt %d, %d dBm, lqi %d\n", got == 2 ? "ack" : "reply", attempt + 1, f.rssi, f.lqi);

    if(got == 2) {
      if(f.len >= 9) {
        S.ap_rssi = (int8_t)f.body[8];
      }
    } else {
      uint16_t iv = oepl2_rd16(&f.body[4]);
      S.interval = iv < MIN_INTERVAL ? MIN_INTERVAL : iv > MAX_INTERVAL ? MAX_INTERVAL : iv;
      S.ap_rssi = (int8_t)f.body[8];
      // Copy the command out of the receive ring: the ring slot goes back to
      // the radio with the next frame
      uint8_t copy[64];
      uint8_t len = f.len < sizeof(copy) ? f.len : sizeof(copy);
      memcpy(copy, f.body, len);
      oepl2_net_radio_off();
      command(copy, len);
    }
    oepl2_net_radio_off();
    return true;
  }
  oepl2_net_radio_off();
  return false;
}

// -----------------------------------------------------------------------------
//                                The screens
// -----------------------------------------------------------------------------
// After the first answered check-in (spec/04 step 4): "paired". Steven's
// "AP Found" screen says just that, with the AP and the signal.
static void show_paired(void)
{
  if(!S.show_paired) {
    return;
  }
  S.show_paired = false;
  oepl_display_set_overlay(ICON_NOT_CONNECTED, false);
  oepl_display_show_infoscreen(INFOSCREEN_BOOT_FOUND_AP);
}

// No check-in for 30 minutes (spec/04 "5."): the no-signal icon, as the OEPL1
// firmware put it on when orphaned: Steven's display redraws what is on the
// screen with the icon.
static void lost_ap(void)
{
  if(S.no_signal || !due(S.last_contact + NOSIG_S)) {
    return;
  }
  DPRINTF("OEPL2: no access point for %lu s\n", (unsigned long)(up() - S.last_contact));
  S.no_signal = true;
  oepl_display_set_overlay(ICON_NOT_CONNECTED, true);
  oepl_display_draw(NULL);
}

// The first answered check-in after losing the AP takes the icon away
static void found_ap(void)
{
  if(!S.no_signal) {
    return;
  }
  S.no_signal = false;
  oepl_display_set_overlay(ICON_NOT_CONNECTED, false);
  oepl_display_draw(NULL);
}

/**************************************************************************//**
 * One step of a paired tag, as the nRF tag's runStep(): scan when there is no
 * AP (or the daily scan is due), identify when needed, check in. Returns the
 * time until the next step.
 *****************************************************************************/
static uint32_t run_step(void)
{
  if(!S.have_ap || due(S.scan_at)) {
    S.have_ap = scan() || S.have_ap;
    S.scan_at = up() + SCAN_PERIOD_S;
    if(!S.have_ap) {
      // spec/04 "5.": a scan every 1 min (5 times), every 5 min (5 times),
      // then every 10 min; a week without an AP: power-save
      if(S.no_ap < 255) {
        S.no_ap++;
      }
      uint32_t ms = S.no_ap <= 5 ? 60000 : S.no_ap <= 10 ? 300000 : 600000;
      DPRINTF("OEPL2 scan: no access point, next try in %lu s\n", (unsigned long)(ms / 1000));
      if(due(S.last_contact + PS_NOAP_S)) {
        power_save();
      }
      lost_ap();
      return ms;
    }
    S.no_ap = 0;
  }

  if(S.ident_pending) {
    oepl2_net_radio_on(S.channel);
    if(oepl2_ident_send(S.ap, S.ka)) {
      S.ident_pending = false;
    }
    oepl2_net_radio_off();
  }

  if(checkin()) {
    S.misses = 0;
    // A checked update: the check-in that just went out told the AP (flag 10
    // and the acknowledgement); apply it after that (spec/10 step 4)
    if(S.ota_pending == 2) {
      DPRINTF("OEPL2 ota: applying\n");
      oepl_display_show_infoscreen(INFOSCREEN_FWU);
      oepl2_ota_apply();
      S.ota_pending = 0;  // returns only when it failed
      S.flags |= OEPL2_CI_OTA_REJECT;
      oepl_fwu_erase();
    }
    if(S.ota_pending == 1) {
      S.ota_pending = 2;  // the next check-in reports it first
    }
    found_ap();
    if(S.interval_now) {
      S.interval_now = false;
      return 0;  // report the image at once (spec/08 "After the transfer")
    }
    if(S.redraw_after_boot && S.image_id) {
      image_draw();  // spec/04: the boot screen doesn't stay; the image comes back
    }
    show_paired();

  } else if(++S.misses >= 3) {
    // spec/04 "4. Fail-over": 3 failed rounds lead to a scan
    S.have_ap = false;
    S.misses = 0;
    return 0;
  }

  uint32_t s = S.soon ? S.soon : S.interval;
  S.soon = 0;
  if(S.misses) {
    if(s > MISS_RETRY_S) {
      s = MISS_RETRY_S;  // the interval itself stays
    }
    lost_ap();
  }
  return s * 1000;
}

// -----------------------------------------------------------------------------
//                       oepl_app.h: start and main loop
// -----------------------------------------------------------------------------
void oepl_app_init(void)
{
  // The reset cause, before oepl_hw_init() reads and clears it
  uint32_t cause = RMU_ResetCauseGet();

  oepl_hw_init();  // Steven's hardware set-up: debug output, NVM, display, ...
  oepl2_net_init();

  // After a firmware update: tell Steven's FWU bookkeeping it is done (as his
  // OEPL1 app did); the check-ins report the new version (TLV 13)
  if(oepl_fwu_is_upgraded()) {
    DPRINTF("OEPL2: firmware updated\n");
    oepl_fwu_confirm_upgrade();
  }

  memset(&S, 0, sizeof(S));
  S.render_done = 0xFFFFFFFF;
  S.wake = WAKE_BOOT;
  S.flags = OEPL2_CI_BOOT;
  S.pend = P_ALL;
  S.reset_reason = (cause & EMU_RSTCAUSE_WDOG0) ? RESET_WATCHDOG
                 : (cause & EMU_RSTCAUSE_SYSREQ) ? RESET_SOFTWARE : RESET_POWER_ON;
  printf("OEPL2 " OEPL2_BUILD " %04x\n", OEPL2_FW_VERSION);

#ifdef OEPL2_CRYPTO_SELFTEST
  oepl2_crypto_selftest();
#endif

  // The battery first: an empty one writes nothing (the epoch below is a
  // flash write) and sends nothing. Its waits must sleep: outside
  // oepl_app_process() the power manager is told not to (in_process), and an
  // empty tag would spin at full current for a day.
  in_process = true;
  measure();
  if(S.supply == OEPL2_POWER_EMPTY) {
    wait_for_battery();
  }
  in_process = false;

  // A new epoch before anything is sent (spec/02 "Stored before use"). This
  // may drop the key (used up, or lost): the key is read after it.
  uint16_t epoch = oepl2_store_next_epoch();
  if(!epoch) {
    // Without a stored counter nothing may be sent. Steven's crash handler
    // reboots after a while; a power cycle tries again.
    oepl_hw_crash(DBG_APP, true, "OEPL2: the message counter can't be stored\n");
  }
  oepl2_net_ctr = (uint32_t)epoch << 16;

  S.unpaired_since = up();
  oepl_hw_init_gpio(gpio_handler);

  if(oepl2_store_get_key(&key)) {
    DPRINTF("OEPL2: paired, channel %d, epoch %u\n", key.channel, epoch);
    start_run();
    // Steven's boot screen, unless "fast boot" is set, as the OEPL1 firmware
    // did; "paired" (AP Found) follows after the first answered check-in.
    uint8_t fastboot = 0;
    if(oepl_nvm_setting_get(OEPL_ENABLE_FASTBOOT, &fastboot, sizeof(fastboot)) != NVM_SUCCESS || !fastboot) {
      oepl_display_show_infoscreen(INFOSCREEN_BOOT);
    }
    // After the first answered check-in: the stored image again, or "paired"
    image_find();
    S.redraw_after_boot = S.image_id != 0;
    S.show_paired = S.image_id == 0;
    return;
  }

  // Unpaired: no stored image is ours
  image_forget_all();

  // Unpaired: show the pairing code (spec/04 "1. Unpaired"). The code is kept
  // until it is used, so a reboot shows the same one.
  if(!oepl2_store_get_code(S.code)) {
    make_code(S.code);
    oepl2_store_put_code(S.code);
  }
  printf("OEPL2: pairing code %.4s-%.4s-%.4s-%.4s, epoch %u\n", S.code, S.code + 4, S.code + 8, S.code + 12, epoch);
  oepl2_derive_kp(S.code, oepl2_self_mac, S.kp);
  oepl_display_set_pairing_code(S.code);
  oepl_display_show_infoscreen(INFOSCREEN_PAIRING);
}

void oepl_app_process(void)
{
  in_process = true;
  if(due(S.batt_at)) {
    measure();
    if(S.supply == OEPL2_POWER_EMPTY) {
      // the last check-in says why the tag goes quiet (TLV 08 state 2)
      oepl2_led_stop(OEPL2_LED_SAVING);
      if(S.paired && S.have_ap) {
        checkin();
      }
      wait_for_battery();
    }
  }
  uint32_t ms = S.paired ? run_step() : pair_step();
  if(ms) {
    app_sleep(ms);
  }
  in_process = false;
}

/**************************************************************************//**
 * Whether the main loop must run oepl_app_process() again instead of sleeping.
 *
 * The OEPL2 app sleeps inside oepl_app_process() (app_sleep(), and the short
 * waits in oepl2_net.c), and the main loop in boilerplate/main.c calls
 * sl_power_manager_sleep() once more after it returns. The power manager asks
 * this function (through app_is_ok_to_sleep() in oepl_hw_abstraction.c)
 * whether that is allowed:
 * - outside oepl_app_process() and the battery check at start: no, the
 *   next step is due at once (the app's own sleep already took the time);
 *   without this the chip would sleep in the main loop with nothing left to
 *   wake it;
 * - inside it: yes, unless a button was pressed (that ends app_sleep()).
 *****************************************************************************/
bool oepl_app_is_event_pending(void)
{
  return !in_process || wake_events != 0;
}

// -----------------------------------------------------------------------------
//          What the rest of the firmware still asks of the radio module
// -----------------------------------------------------------------------------
// oepl_display.c and oepl_hw_abstraction.c call these three functions of the
// OEPL1 radio interface (oepl_radio.h); with oepl_radio.c gone from this branch,
// they are answered here, with the same meaning.

// The power manager's wake-up hooks: whether the main loop has to run
bool oepl_radio_is_event_pending(void)
{
  return oepl2_net_event_pending();
}

// Our MAC for the screens, most significant byte first (as oepl_radio.c's
// get_mac_be(): the reverse of the air order)
void oepl_radio_get_mac(uint8_t mac[8])
{
  for(int i = 0; i < 8; i++) {
    mac[i] = oepl2_self_mac[7 - i];
  }
}

// The AP we talk to, for the "AP Found" screen (same byte order as OEPL1:
// air order; oepl_display.c prints it from the last byte down)
bool oepl_radio_get_ap_link(uint8_t* channel, uint8_t AP_mac[8], uint8_t* lqi, int8_t* rssi)
{
  if(!S.paired || !S.have_ap) {
    return false;
  }
  *channel = S.channel;
  memcpy(AP_mac, S.ap, 8);
  *lqi = S.lqi;
  *rssi = S.rssi;
  return true;
}

// RAIL's single event callback, from interrupt context (see oepl2_net.c)
void sl_rail_util_on_event(RAIL_Handle_t rail_handle, RAIL_Events_t events)
{
  oepl2_net_rail_event(rail_handle, events);
}
