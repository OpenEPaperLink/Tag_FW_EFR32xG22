/******************************************************************************
 * OEPL2 LED patterns (command 12 LED), played on the tag's LED.
 *
 * Spec: OEPL2_Protocol spec/06-commands.md "LED patterns", CHECKIN TLV 0A
 * (spec/05), identify TLV 11 (spec/07).
 * Reference: the nRF52811 M3 tag's led2.cpp. The LED itself is driven with
 * Steven's oepl_hw_set_led() (oepl_hw_abstraction.c: plain GPIO for fully
 * on/off channels, PWM otherwise), and the pattern runs on the sleeptimer as
 * his OEPL1 player (oepl_led.c) does, so it carries on while the tag sleeps.
 *****************************************************************************/
#ifndef OEPL2_LED_H
#define OEPL2_LED_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// spec/06: at most 7 flashes of 3 bytes (the AP's 24 command bytes), each
// lit for 1..15 ms
#define OEPL2_LED_MAX_FLASHES 7
#define OEPL2_LED_MAX_ON_MS   15

// CHECKIN TLV 0A states (spec/05)
enum {
  OEPL2_LED_OFF = 0,     ///< time is up, or switched off
  OEPL2_LED_RUNNING = 1,
  OEPL2_LED_USER = 2,    ///< ended by a button or a phone
  OEPL2_LED_SAVING = 3,  ///< off because of a low battery or no network
};

/// Start the pattern from a LED command's arguments: `time(2) flash*n`.
/// n = 0, or time = 0: the LED off.
void oepl2_led_command(const uint8_t* args, uint8_t len);
/// A button or a phone: ends a pattern that asked for it (time bit 15)
void oepl2_led_user(void);
/// Stop, with the state to report
void oepl2_led_stop(uint8_t state);

/// A pattern refused (low battery): stop any, and report state 3 (SAVING) in
/// the next check-in, also when nothing was running
void oepl2_led_refuse(void);

/// The state for CHECKIN TLV 0A, and whether it changed since the last call
/// to oepl2_led_state_sent()
uint8_t oepl2_led_state(void);
bool oepl2_led_state_changed(void);
void oepl2_led_state_sent(void);

#ifdef __cplusplus
}
#endif

#endif // OEPL2_LED_H
