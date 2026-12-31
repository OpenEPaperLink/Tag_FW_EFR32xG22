/******************************************************************************
 * OEPL2 image transfers: fetching an image (or firmware) from the AP, block
 * by block, at the tag's own pace.
 *
 * Spec: OEPL2_Protocol spec/08-images.md (BLOCK_REQ, PART, PART_AUTH,
 * BLOCK_WAIT, block MACs), spec/03-radio.md (the message formats).
 * Reference: the nRF52811 M3 tag's image.cpp (request(), take(), collect(),
 * transfer()), without its double buffering: each 4 KB block is written to
 * flash before the next one is asked for.
 *****************************************************************************/
#ifndef OEPL2_IMAGE_H
#define OEPL2_IMAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "oepl2_defs.h"

#ifdef __cplusplus
extern "C" {
#endif

// Block size: 1 << 12 = 4 KB, the unit Steven's image slots and FWU slot are
// written in (oepl_nvm_write_image_bytes(), oepl_fwu_write()).
#define OEPL2_BLOCK_SHIFT 12
#define OEPL2_BLOCK_SIZE  (1u << OEPL2_BLOCK_SHIFT)

/// What an IMAGE command announces (spec/06, spec/08): `id(4) size(4) type flags`
typedef struct {
  uint32_t id;
  uint32_t size;
  uint8_t type;   ///< 0x20 raw 1bpp, 0x21 raw 2bpp, 0xF1 firmware, ...
  uint8_t flags;  ///< 01 authenticated only, 02 store don't draw, 04 force (firmware)
} oepl2_image_req_t;

// The IMAGE flags (01 authenticated only, 02 store don't draw, 04 force) are
// OEPL2_IMG_* in oepl2_defs.h.

/// Where a received block goes: called once per block, in order, with the
/// block's offset in the file and its (verified) data. Returns false when
/// it couldn't be stored, which ends the transfer.
typedef bool (*oepl2_block_sink_t)(size_t offset, const uint8_t* data, size_t len);

/**************************************************************************//**
 * Fetch the whole file announced in r from the AP (mac ap, key ka) on the
 * current channel, handing each block to sink. The radio must be on.
 * Returns true when every block arrived, verified, and was stored.
 *****************************************************************************/
bool oepl2_image_fetch(const oepl2_image_req_t* r, const uint8_t ap[8], const uint8_t ka[16],
                       oepl2_block_sink_t sink);

#ifdef __cplusplus
}
#endif

#endif // OEPL2_IMAGE_H
