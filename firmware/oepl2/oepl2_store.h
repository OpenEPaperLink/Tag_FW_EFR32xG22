/******************************************************************************
 * OEPL2 persistent state in NVM3: the tag key record, the pairing code and the
 * message counter epoch.
 *
 * Spec: OEPL2_Protocol spec/02-security.md ("Freshness and replay protection")
 * and spec/04-tag-behaviour.md (1. Unpaired, step 4 "Paired").
 * Reference: the nRF52811 M3 tag's store.cpp keeps the same three records
 * (KV_KEY, KV_CODE, KV_EPOCH) in its own flash key/value store. Here NVM3
 * already gives power-loss-safe records, so this file is only the rules on
 * top of it.
 *
 * The objects live in NVM3 next to Steven's settings and image metadata, at
 * object ids 0x3000 and up (oepl_nvm.c uses 0x0000-0x0100, 0x1000-0x1002 and
 * 0x2000-0x2010).
 *****************************************************************************/
#ifndef OEPL2_STORE_H
#define OEPL2_STORE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The pairing code as kept: 15 random letters and the check letter, no dashes
// and no terminating 0 (spec/02 "Pairing code and KDF").
#define OEPL2_CODE_CHARS 16

/// What the tag keeps after pairing: the body of the JOIN_ACCEPT
/// (spec/03: `Kt(16) netId(8) channel interval(2) rsv`), and the channel of
/// the AP it chose last, so the next boot starts there (spec/04 "2. Scan").
typedef struct __attribute__((packed)) {
  uint8_t kt[16];       ///< the tag key Kt; never used on air, only to derive Ka
  uint8_t net_id[8];    ///< the network (coordinator) id
  uint8_t channel;      ///< channel of the last chosen AP
  uint8_t reserved;
  uint16_t interval;    ///< check-in interval in seconds, from the JOIN_ACCEPT
} oepl2_keyrec_t;

/// The key record. False when the tag is not paired.
bool oepl2_store_get_key(oepl2_keyrec_t* rec);
/// Store the key record (after pairing, or a new channel). False when it
/// could not be written.
bool oepl2_store_put_key(const oepl2_keyrec_t* rec);

/// The pairing code (OEPL2_CODE_CHARS letters). False when there is none.
bool oepl2_store_get_code(char code[OEPL2_CODE_CHARS]);
bool oepl2_store_put_code(const char code[OEPL2_CODE_CHARS]);

/// The battery type (BATTERY command, spec/06 "Battery type"; oepl2_battery.h):
/// 0 when it was never set. Kept through UNPAIR: forget() leaves it.
uint8_t oepl2_store_get_batt(void);
/// Store the battery type. False when it could not be written.
bool oepl2_store_put_batt(uint8_t t);

/// Forget the pairing: key and code (UNPAIR, a used-up counter, ...).
/// The epoch stays, as the spec allows: it keeps counting up.
void oepl2_store_forget(void);
/// Forget only the pairing code: it is used up once the tag is paired
/// (spec/02: the next pairing shows a new code).
void oepl2_store_forget_code(void);

/**************************************************************************//**
 * Count the message counter epoch up, store it, and return it.
 *
 * Message counters are `epoch << 16 | n` (spec/02), and a counter may never
 * be used twice with the same key. So at every boot, and whenever n wraps, the
 * tag moves to a new epoch, and it stores that epoch before it sends anything
 * with it.
 *
 * Returns the new epoch (1..0xFFFE), or 0 when it could not be stored: then
 * the caller MUST NOT send anything sealed.
 *
 * When the epoch record is lost while a key survives, or the epoch would pass
 * 0xFFFE, the key (and the code) are deleted first and the count restarts at 1:
 * the tag has to be paired again (spec/02 "Used up").
 *****************************************************************************/
uint16_t oepl2_store_next_epoch(void);

#ifdef __cplusplus
}
#endif

#endif // OEPL2_STORE_H
