/******************************************************************************
 * OEPL2 frames over 802.15.4 on the EFR32xG22 radio (RAIL): building,
 * sending, receiving, sealing and opening them.
 *
 * Spec: OEPL2_Protocol spec/03-radio.md (frame format, messages, timing) and
 * spec/02-security.md ("Sealed frames", "Freshness and replay protection").
 * Reference: the nRF52811 M3 tag's net.cpp / net.h, function for function;
 * the RAIL parts (FIFO, address filter, PHR handling) follow Steven's OEPL1
 * radio module oepl_radio.c.
 *
 * Everything here blocks: a send returns once the frame is on air (or the
 * channel stayed busy), a receive waits, asleep, until a frame arrives or the
 * deadline passes. Received frames are copied into a small ring in the radio
 * interrupt, so a burst of image parts is not lost while the main loop works.
 *****************************************************************************/
#ifndef OEPL2_NET_H
#define OEPL2_NET_H

#include <stdbool.h>
#include <stdint.h>

#include "rail.h"

#ifdef __cplusplus
extern "C" {
#endif

/// A received frame, still in the receive ring: valid until the next
/// oepl2_net_next() / oepl2_net_receive() call.
typedef struct {
  uint8_t type;      ///< message type (first payload byte)
  uint8_t len;       ///< body length; for sealed types only after oepl2_net_open()
  int8_t rssi;       ///< dBm, as the radio measured the frame
  uint8_t lqi;
  uint8_t raw_len;   ///< MAC frame length without the FCS
  uint8_t* raw;      ///< the MAC frame, from the frame control field on
  uint8_t* src;      ///< the sender's long address (8 bytes, air order)
  uint8_t* body;     ///< the body: after the type for plain types, after type
                     ///< and counter for sealed types (0x40 and up)
  uint8_t hdr_len;   ///< length of the MAC header
} oepl2_frame_t;

/// The tag's own MAC address, in air order (least significant byte first):
/// DEVINFO's EUI-64, as Steven's OEPL1 radio uses it.
extern uint8_t oepl2_self_mac[8];

/// The next message counter (spec/02: epoch << 16 | n).
extern uint32_t oepl2_net_ctr;

/// Frames that failed verification (for the logs)
extern uint32_t oepl2_net_rx_forged;

/// Called once at start: radio power management, TX FIFO, PAN id and address
/// filter. The counter is set separately, from oepl2_store_next_epoch().
void oepl2_net_init(void);

/// RAIL's event callback, routed here by sl_rail_util_on_event(). Runs in
/// interrupt context.
void oepl2_net_rail_event(RAIL_Handle_t handle, RAIL_Events_t events);

/// Receiver on, on this channel (15, 20, 25 or 26). Drops frames still queued.
void oepl2_net_radio_on(uint8_t channel);
/// Receiver off: the radio's biggest power user.
void oepl2_net_radio_off(void);

/// JOIN_REQ (spec/03, spec/04 "1. Unpaired"), broadcast, plain.
bool oepl2_net_send_join_req(uint8_t hw_type, uint16_t fw, uint16_t w, uint16_t h,
                             uint8_t colors, uint8_t rejects);
/// DISCOVER (spec/04 "2. Scan"), broadcast, plain. Returns the counter it
/// carried: the AP_HERE answers echo it.
uint32_t oepl2_net_send_discover(void);

/// Seal a frame for dst under key (spec/02 "Sealed frames") into the transmit
/// buffer, and return the counter it used. ack_token (may be NULL) receives
/// the token the AP's ACK will carry if this is a CHECKIN.
uint32_t oepl2_net_seal(uint8_t type, const uint8_t dst[8], const uint8_t key[16], uint8_t key_id,
                        const uint8_t* body, uint8_t len, uint8_t ack_token[8]);
/// Send what oepl2_net_seal() prepared. False when the channel stayed busy.
bool oepl2_net_send_sealed(void);

/// The next received frame, if there is one (doesn't wait).
bool oepl2_net_next(oepl2_frame_t* f);
/// Wait, asleep, for the next frame until `ms` after t0 (oepl2_ms() time).
bool oepl2_net_receive(oepl2_frame_t* f, uint32_t t0, uint32_t ms);
/// Verify and decrypt a sealed frame in place. False (and len 0) when it
/// doesn't verify under this key.
bool oepl2_net_open(oepl2_frame_t* f, const uint8_t key[16], uint8_t key_id);
/// Drop every frame still queued.
void oepl2_net_flush(void);

/// Milliseconds since boot (32 bits: wraps after 49 days; only differences are used).
uint32_t oepl2_ms(void);
/// Sleep this long (EM2 when the radio is off, EM1 while it receives).
void oepl2_sleep_ms(uint32_t ms);
/// The same, but return early as soon as *stop is non-zero (set by an
/// interrupt, e.g. a button). stop may be NULL.
void oepl2_sleep_ms_or(uint32_t ms, volatile const uint32_t* stop);

/// True while something this module waits for has happened and the main loop
/// should run: the sleep timer fired, a frame arrived, a transmission ended.
/// The power manager's wake-up hooks (app_sleep_on_isr_exit() and
/// app_is_ok_to_sleep() in oepl_hw_abstraction.c) ask this, through
/// oepl_radio_is_event_pending(): otherwise an interrupt would not end
/// sl_power_manager_sleep().
bool oepl2_net_event_pending(void);

// Little-endian helpers, as on air
static inline uint16_t oepl2_rd16(const uint8_t* p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t oepl2_rd32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static inline void oepl2_wr16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void oepl2_wr32(uint8_t* p, uint32_t v) { oepl2_wr16(p, (uint16_t)v); oepl2_wr16(p + 2, (uint16_t)(v >> 16)); }

#ifdef __cplusplus
}
#endif

#endif // OEPL2_NET_H
