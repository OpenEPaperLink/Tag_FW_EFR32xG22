/******************************************************************************
 * OEPL2 persistent state in NVM3, see oepl2_store.h.
 *
 * Spec: OEPL2_Protocol spec/02-security.md "Freshness and replay protection".
 * Reference: the nRF52811 M3 tag's store.cpp, storeNextEpoch().
 *****************************************************************************/
#include "oepl2_store.h"

#include <stdio.h>
#include <string.h>

#include "nvm3_default.h"

// NVM3 object ids, see oepl2_store.h for the ranges oepl_nvm.c already uses
#define OEPL2_NVM3_KEY    0x3000  // oepl2_keyrec_t
#define OEPL2_NVM3_CODE   0x3001  // 16 characters
#define OEPL2_NVM3_EPOCH  0x3002  // an NVM3 counter object
#define OEPL2_NVM3_BATT   0x3003  // the battery type, 1 byte; absent: type 0

// The highest epoch that may be handed out. The next one would need epoch
// 0x10000, which doesn't fit in the counter's top 16 bits (spec/02 "Used up").
#define OEPL2_EPOCH_MAX 0xFFFE

bool oepl2_store_get_key(oepl2_keyrec_t* rec)
{
  return nvm3_readData(nvm3_defaultHandle, OEPL2_NVM3_KEY, rec, sizeof(*rec)) == ECODE_NVM3_OK;
}

bool oepl2_store_put_key(const oepl2_keyrec_t* rec)
{
  oepl2_keyrec_t old;
  // NVM3 writes wear the flash: skip the write when nothing changes
  if(oepl2_store_get_key(&old) && memcmp(&old, rec, sizeof(old)) == 0) {
    return true;
  }
  return nvm3_writeData(nvm3_defaultHandle, OEPL2_NVM3_KEY, rec, sizeof(*rec)) == ECODE_NVM3_OK;
}

bool oepl2_store_get_code(char code[OEPL2_CODE_CHARS])
{
  return nvm3_readData(nvm3_defaultHandle, OEPL2_NVM3_CODE, code, OEPL2_CODE_CHARS) == ECODE_NVM3_OK;
}

bool oepl2_store_put_code(const char code[OEPL2_CODE_CHARS])
{
  return nvm3_writeData(nvm3_defaultHandle, OEPL2_NVM3_CODE, code, OEPL2_CODE_CHARS) == ECODE_NVM3_OK;
}

uint8_t oepl2_store_get_batt(void)
{
  uint8_t t;
  if(nvm3_readData(nvm3_defaultHandle, OEPL2_NVM3_BATT, &t, 1) != ECODE_NVM3_OK) {
    return 0;  // never set: primary cells
  }
  return t;
}

bool oepl2_store_put_batt(uint8_t t)
{
  if(t == oepl2_store_get_batt()) {
    return true;  // no flash write when nothing changes
  }
  if(t == 0) {  // the default: no object at all (as a tag that was never told)
    return nvm3_deleteObject(nvm3_defaultHandle, OEPL2_NVM3_BATT) == ECODE_NVM3_OK;
  }
  return nvm3_writeData(nvm3_defaultHandle, OEPL2_NVM3_BATT, &t, 1) == ECODE_NVM3_OK;
}

void oepl2_store_forget(void)
{
  // Deleting an object that isn't there is fine (ECODE_NVM3_ERR_KEY_NOT_FOUND)
  nvm3_deleteObject(nvm3_defaultHandle, OEPL2_NVM3_KEY);
  nvm3_deleteObject(nvm3_defaultHandle, OEPL2_NVM3_CODE);
}

void oepl2_store_forget_code(void)
{
  nvm3_deleteObject(nvm3_defaultHandle, OEPL2_NVM3_CODE);
}

uint16_t oepl2_store_next_epoch(void)
{
  uint32_t epoch = 0;
  bool known = nvm3_readCounter(nvm3_defaultHandle, OEPL2_NVM3_EPOCH, &epoch) == ECODE_NVM3_OK;

  if(!known || epoch >= OEPL2_EPOCH_MAX) {
    // There is no epoch that is surely new for the key we may still have:
    // the key has to go (spec/02 "Used up"). Its pairing code goes with it,
    // so the next pairing shows a new code; an unpaired tag whose epoch
    // restarts gets a new code as well.
    //
    // Order (spec/02): key and code first, the epoch reset last, so a power
    // loss in between never leaves an old key with a new, lower count.
    oepl2_keyrec_t rec;
    char code[OEPL2_CODE_CHARS];
    if(oepl2_store_get_key(&rec) || oepl2_store_get_code(code)) {
      printf("OEPL2 store: message counter %s, forgetting the pairing\n", known ? "used up" : "lost");
      oepl2_store_forget();
      if(oepl2_store_get_key(&rec) || oepl2_store_get_code(code)) {
        return 0;  // couldn't delete: don't send
      }
    }
    if(nvm3_writeCounter(nvm3_defaultHandle, OEPL2_NVM3_EPOCH, 0) != ECODE_NVM3_OK) {
      return 0;
    }
  }

  // Count up, then read it back: only an epoch that is surely stored may be
  // used (spec/02 "Stored before use"). nvm3_incrementCounter() is NVM3's own
  // power-loss-safe counter object, made for exactly this.
  uint32_t next = 0, check = 0;
  if(nvm3_incrementCounter(nvm3_defaultHandle, OEPL2_NVM3_EPOCH, &next) != ECODE_NVM3_OK) {
    return 0;
  }
  if(nvm3_readCounter(nvm3_defaultHandle, OEPL2_NVM3_EPOCH, &check) != ECODE_NVM3_OK || check != next) {
    return 0;
  }
  if(next == 0 || next > OEPL2_EPOCH_MAX) {
    return 0;  // can't happen after the reset above; refuse rather than wrap
  }
  return (uint16_t)next;
}
