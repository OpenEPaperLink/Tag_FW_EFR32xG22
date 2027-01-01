/******************************************************************************
 * OEPL2 LED patterns, see oepl2_led.h.
 *
 * Spec: OEPL2_Protocol spec/06-commands.md "LED patterns".
 * Reference: the nRF52811 M3 tag's led2.cpp (ledCommand(), ledStop(),
 * ledUser()); the timing runs on sleeptimer callbacks like Steven's OEPL1
 * player in oepl_led.c, so the CPU sleeps between flashes.
 *
 * A pattern is up to 7 flashes; each lights the LED in one colour for 1..15 ms
 * and is followed by a pause. The flashes repeat until the pattern's time is
 * up (time bits 0-14, in 10 s; 7FFF: until told otherwise), or a button ends
 * it when time bit 15 asks for that.
 *****************************************************************************/
#include "oepl2_led.h"

#include <stdio.h>
#include <string.h>

#include "sl_sleeptimer.h"
#include "oepl_hw_abstraction.h"

#define DPRINTF(...) oepl_hw_debugprint(DBG_LED, __VA_ARGS__)

typedef struct {
  uint8_t color;    // for oepl_hw_set_led(): RGB 3-3-2 bits
  uint8_t on_ms;    // 0: only a pause
  uint32_t pause_ms;
} flash_t;

static flash_t flashes[OEPL2_LED_MAX_FLASHES];
static uint8_t count;        // flashes in the pattern; 0: no pattern
static uint8_t next;         // the next flash
static bool lit;             // the LED is on now: the timer ends the flash
static bool user_ends;       // a button ends it (time bit 15)
static uint64_t end_tick;    // the pattern's end, 0: none
static uint8_t state = OEPL2_LED_OFF;
static bool state_changed;
static sl_sleeptimer_timer_handle_t timer;

/**************************************************************************//**
 * A level 0..15 "as the eye sees it" (spec/06: the top 4 bits of an sRGB
 * value; the tag applies the gamma) to the drive level Steven's
 * oepl_hw_set_led() takes, 0..max (7 for red and green, 3 for blue).
 * Gamma 2, as the nRF tag: duty = level^2 / 225.
 *****************************************************************************/
static uint8_t drive(uint8_t level, uint8_t max)
{
  uint32_t d = ((uint32_t)level * level * max + 112) / 225;
  if(level && !d) {
    d = 1;  // a dim colour stays visible rather than going dark
  }
  return (uint8_t)d;
}

static void timer_cb(sl_sleeptimer_timer_handle_t* h, void* data);

static void schedule(uint32_t ms)
{
  sl_sleeptimer_start_timer_ms(&timer, ms ? ms : 1, timer_cb, NULL, 0,
                               SL_SLEEPTIMER_NO_HIGH_PRECISION_HF_CLOCKS_REQUIRED_FLAG);
}

static void set_state(uint8_t s)
{
  if(s != state) {
    state = s;
    state_changed = true;
  }
}

// One step of the pattern, in the sleeptimer's interrupt
static void timer_cb(sl_sleeptimer_timer_handle_t* h, void* data)
{
  (void)h;
  (void)data;
  if(!count) {
    return;
  }
  if(lit) {
    // the end of a flash: off, then its pause
    oepl_hw_set_led(0, false);
    lit = false;
    schedule(flashes[next].pause_ms);
    next = (uint8_t)((next + 1) % count);
    return;
  }
  if(end_tick && sl_sleeptimer_get_tick_count64() >= end_tick) {
    oepl2_led_stop(OEPL2_LED_OFF);  // time is up
    return;
  }
  const flash_t* f = &flashes[next];
  if(f->on_ms && f->color) {
    oepl_hw_set_led(f->color, true);
    lit = true;
    schedule(f->on_ms);
  } else {
    // a pause only (on = 0, or every level 0)
    schedule(f->on_ms + f->pause_ms);
    next = (uint8_t)((next + 1) % count);
  }
}

void oepl2_led_stop(uint8_t s)
{
  sl_sleeptimer_stop_timer(&timer);
  oepl_hw_set_led(0, false);
  lit = false;
  if(count) {
    count = 0;
    set_state(s);
  }
}

void oepl2_led_refuse(void)
{
  oepl2_led_stop(OEPL2_LED_SAVING);
  // Reported even when nothing ran, or the state was 3 already: without it
  // the coordinator takes the new pattern as running (spec/05 TLV 0A).
  state = OEPL2_LED_SAVING;
  state_changed = true;
}

void oepl2_led_user(void)
{
  if(count && user_ends) {
    oepl2_led_stop(OEPL2_LED_USER);
  }
}

void oepl2_led_command(const uint8_t* a, uint8_t n)
{
  // time(2), then per flash: red << 4 | green, blue << 4 | on, pause
  uint32_t time = n < 2 ? 0 : (uint32_t)(a[0] | a[1] << 8);
  uint8_t c = n < 2 ? 0 : (uint8_t)((n - 2) / 3);
  uint32_t cycle = 0;

  oepl2_led_stop(OEPL2_LED_OFF);  // a new command replaces the pattern at once
  if(c > OEPL2_LED_MAX_FLASHES) {
    c = OEPL2_LED_MAX_FLASHES;
  }
  for(uint8_t i = 0; i < c; i++) {
    const uint8_t* b = &a[2 + 3 * i];
    uint8_t r = b[0] >> 4, g = b[0] & 15, bl = b[1] >> 4, on = b[1] & 15;
    flashes[i].color = (uint8_t)(drive(r, 7) << 5 | drive(g, 7) << 2 | drive(bl, 3));
    flashes[i].on_ms = on;
    // pause: bit 7 clear = n x 10 ms, bit 7 set = (n & 7F) x 250 ms
    flashes[i].pause_ms = b[2] & 0x80 ? (uint32_t)(b[2] & 0x7F) * 250 : (uint32_t)b[2] * 10;
    cycle += on + flashes[i].pause_ms;
  }
  user_ends = (time & 0x8000) != 0;
  time &= 0x7FFF;
  if(!time || !cycle || !c) {
    DPRINTF("OEPL2 led: off\n");
    return;  // state OFF, set by the stop above if a pattern ran
  }
  end_tick = 0;
  if(time != 0x7FFF) {
    end_tick = sl_sleeptimer_get_tick_count64()
               + (uint64_t)time * 10 * sl_sleeptimer_get_timer_frequency();
  }
  count = c;
  next = 0;
  set_state(OEPL2_LED_RUNNING);
  DPRINTF("OEPL2 led: %d flashes in %lu ms, for %lu s%s\n", c, (unsigned long)cycle,
          (unsigned long)(time * 10), user_ends ? ", or until a press" : "");
  schedule(1);
}

uint8_t oepl2_led_state(void)
{
  return state;
}

bool oepl2_led_state_changed(void)
{
  return state_changed;
}

void oepl2_led_state_sent(void)
{
  state_changed = false;
}
