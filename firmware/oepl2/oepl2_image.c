/******************************************************************************
 * OEPL2 image transfers, see oepl2_image.h.
 *
 * Spec: OEPL2_Protocol spec/08-images.md.
 * Reference: the nRF52811 M3 tag's image.cpp, functions request(), take(),
 * collect(), startBlock(), transfer().
 *
 * One block at a time: the tag sends BLOCK_REQ with a mask of the parts it
 * still needs, the AP answers with a burst of parts (or BLOCK_WAIT while it
 * fetches the block from the coordinator), the tag asks again for whatever
 * is missing. A complete block is verified (CCM per part for PART, the block
 * MAC for PART_AUTH) and handed to the sink, which writes it to flash.
 *****************************************************************************/
#include "oepl2_image.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "oepl2_defs.h"
#include "oepl2_crypto.h"
#include "oepl2_net.h"
#include "oepl_hw_abstraction.h"
#include "oepl_display.h"       // oepl_display_is_drawing()
#include "oepl_drawing_capi.h"  // C_flushDrawItems()

#define DPRINTF(...) oepl_hw_debugprint(DBG_APP, __VA_ARGS__)

// spec/08 "BLOCK_REQ": data bytes per part, at most 88 for PART_AUTH, 84 for
// PART (the sealed frame has the counter and MIC on top)
#define PART_AUTH_SIZE 88
#define PART_SIZE      84
// Most parts per request (spec/08 `burst`): a whole 4 KB block. The parts go
// from the receive ring straight into the block buffer, so nothing limits it.
#define BURST          64
// Requests per block before the transfer is given up (as the nRF tag)
#define ATTEMPTS       12

// The state of one block being collected
typedef struct {
  const oepl2_image_req_t* r;
  const uint8_t* ap;
  const uint8_t* ka;
  bool auth;            // PART_AUTH (plain + block MAC) instead of PART (sealed)
  bool have_mac;        // the block MAC from the first PART_AUTH of this block
  bool burst_over;      // the last part asked for came: no need to listen on
  uint8_t part;         // data bytes per part
  uint8_t last;         // highest part index asked for
  uint16_t block;
  uint16_t wait_ms;     // from a BLOCK_WAIT: how long the AP needs
  uint32_t len;         // bytes in this block
  uint32_t first_ctr;   // the first counter of this transfer: PARTs echo ours
  uint64_t want, all;   // bit i: part i still missing / part i exists
  uint8_t mac[8];       // the block MAC the AP sent
  uint8_t kmac[16];     // Kmac = AES(Ka, "OEPL2-BLOCK-MAC" 00)
  uint8_t* buf;         // OEPL2_BLOCK_SIZE bytes
} xfer_t;

/**************************************************************************//**
 * BLOCK_REQ (spec/08): imageId(4) block(2) blockShift partSize burst gapQ
 * flags mask(8). gapQ 0: the tag needs no pause between parts. flags 0: no
 * 802.15.4 ACKs on the parts; a lost part is simply asked for again (spec/03:
 * "A tag doesn't depend on ACKs for image parts").
 *****************************************************************************/
static void request(xfer_t* x)
{
  uint8_t b[19];
  oepl2_wr32(b, x->r->id);
  oepl2_wr16(&b[4], x->block);
  b[6] = OEPL2_BLOCK_SHIFT;
  b[7] = x->part;
  b[8] = BURST;
  b[9] = 0;
  b[10] = 0;
  oepl2_wr32(&b[11], (uint32_t)x->want);
  oepl2_wr32(&b[15], (uint32_t)(x->want >> 32));
  x->wait_ms = 0;
  x->burst_over = false;
  x->last = (uint8_t)(63 - __builtin_clzll(x->want));
  oepl2_net_seal(OEPL2_MSG_BLOCK_REQ, x->ap, x->ka, OEPL2_KEYID_TAG, b, sizeof(b), NULL);
  oepl2_net_send_sealed();
}

/**************************************************************************//**
 * One received frame. Returns true when it brought a part we still wanted.
 * - BLOCK_WAIT (plain): imageId(4) block(2) waitMs(2): keep listening. A
 *   forged one can only make us listen a little longer, so it is clamped.
 * - PART (sealed): echoCtr(4) block(2) part data; the echoed counter must be
 *   one of this transfer's requests.
 * - PART_AUTH (plain): imageId(4) block(2) part blockMac(8) data; trusted
 *   only once the whole block checks out against the block MAC.
 *****************************************************************************/
static bool take(xfer_t* x, oepl2_frame_t* f)
{
  const uint8_t* data;
  uint32_t n, len, part;

  if(memcmp(f->src, x->ap, 8) != 0) {
    return false;
  }
  if(f->type == OEPL2_MSG_BLOCK_WAIT && f->len >= 8 && oepl2_rd32(f->body) == x->r->id
     && oepl2_rd16(&f->body[4]) == x->block) {
    uint16_t w = oepl2_rd16(&f->body[6]);
    x->wait_ms = w < 20 ? 20 : w > 500 ? 500 : w;
    return false;
  }
  if(f->type == OEPL2_MSG_PART && !x->auth) {
    if(!oepl2_net_open(f, x->ka, OEPL2_KEYID_TAG) || f->len < 8
       || (int32_t)(oepl2_rd32(f->body) - x->first_ctr) < 0 || oepl2_rd16(&f->body[4]) != x->block) {
      return false;
    }
    part = f->body[6];
    data = &f->body[7];
    n = f->len - 7u;
  } else if(f->type == OEPL2_MSG_PART_AUTH && x->auth) {
    if(f->len < 16 || oepl2_rd32(f->body) != x->r->id || oepl2_rd16(&f->body[4]) != x->block) {
      return false;
    }
    if(!x->have_mac) {
      memcpy(x->mac, &f->body[7], 8);
      x->have_mac = true;
    }
    part = f->body[6];
    data = &f->body[15];
    n = f->len - 15u;
  } else {
    return false;
  }

  if(part == x->last) {
    x->burst_over = true;  // parts come in order: the burst is over
  }
  if(part >= 64 || !((x->want >> part) & 1)) {
    return false;  // a duplicate
  }
  len = x->len - part * x->part;
  if(len > x->part) {
    len = x->part;
  }
  if(n != len) {
    return false;
  }
  memcpy(&x->buf[part * x->part], data, len);
  x->want &= ~(1ull << part);
  return true;
}

/**************************************************************************//**
 * The block MAC (spec/08 "Parts"): an 8-byte CBC-MAC under Kmac over
 * B0 = imageId(4) block(2) len(2) "OP2BLKMC", then the block data, zero-padded.
 *****************************************************************************/
static bool block_mac_ok(xfer_t* x)
{
  uint8_t m[16];
  oepl2_wr32(m, x->r->id);
  oepl2_wr16(&m[4], x->block);
  oepl2_wr16(&m[6], (uint16_t)x->len);
  memcpy(&m[8], "OP2BLKMC", 8);
  oepl2_aes_block(x->kmac, m);
  for(uint32_t at = 0; at < x->len; at += 16) {
    uint32_t n = x->len - at < 16 ? x->len - at : 16;
    for(uint32_t i = 0; i < n; i++) {
      m[i] ^= x->buf[at + i];
    }
    oepl2_aes_block(x->kmac, m);
  }
  return x->have_mac && memcmp(m, x->mac, 8) == 0;
}

/**************************************************************************//**
 * Listen for the burst that answers one request (as the nRF tag's collect()):
 * the AP answers within a few ms, so the first request of a block waits 12 ms,
 * later ones 40 ms; once parts come, 25 ms of silence ends the burst; a
 * BLOCK_WAIT extends the wait to what the AP announced (at most 8 times).
 *****************************************************************************/
static void collect(xfer_t* x, bool first)
{
  oepl2_frame_t f;
  uint32_t last = oepl2_ms(), start = last, win = first ? 12 : 40, waits = 0;
  while(x->want && !x->burst_over && oepl2_ms() - last < win && oepl2_ms() - start < 4000) {
    if(!oepl2_net_receive(&f, last, win)) {
      break;
    }
    if(take(x, &f)) {
      last = oepl2_ms();
      win = 25;
    } else if(x->wait_ms && waits < 8) {
      last = oepl2_ms();
      win = x->wait_ms;
      x->wait_ms = 0;
      waits++;
    }
  }
}

bool oepl2_image_fetch(const oepl2_image_req_t* r, const uint8_t ap[8], const uint8_t ka[16],
                       oepl2_block_sink_t sink)
{
  static xfer_t x;  // static: keeps the 100-odd bytes off the stack
  uint32_t nblocks = (r->size + OEPL2_BLOCK_SIZE - 1) >> OEPL2_BLOCK_SHIFT;
  uint32_t t0 = oepl2_ms(), requests = 0;
  bool ok = true;

  memset(&x, 0, sizeof(x));
  x.r = r;
  x.ap = ap;
  x.ka = ka;
  x.auth = (r->flags & OEPL2_IMG_AUTH_ONLY) != 0;
  x.part = x.auth ? PART_AUTH_SIZE : PART_SIZE;
  x.first_ctr = oepl2_net_ctr;
  if(x.auth) {
    oepl2_derive_kmac(ka, x.kmac);
  }
  // The display code keeps the last picture's draw items until the next draw
  // (oepl_display_show_image() flushes them first and builds new ones from
  // flash). For a zlib picture they hold two decompressors, about 13 KB of
  // the heap, and then this block buffer wouldn't fit. Nothing is drawing
  // now (the app only fetches between draws), so they can go.
  if(!oepl_display_is_drawing()) {
    C_flushDrawItems();
  }
  x.buf = (uint8_t*)malloc(OEPL2_BLOCK_SIZE);
  if(!x.buf) {
    DPRINTF("OEPL2 img: no memory for a block\n");
    return false;
  }
  oepl2_net_flush();

  for(uint32_t block = 0; block < nblocks && ok; block++) {
    // startBlock(): its length, and every part wanted
    uint32_t rest = r->size - (block << OEPL2_BLOCK_SHIFT), parts;
    x.block = (uint16_t)block;
    x.len = rest > OEPL2_BLOCK_SIZE ? OEPL2_BLOCK_SIZE : rest;
    parts = (x.len + x.part - 1) / x.part;
    x.all = parts >= 64 ? ~0ull : (1ull << parts) - 1;
    x.want = x.all;
    x.have_mac = false;

    int attempt;
    for(attempt = 0; attempt < ATTEMPTS; attempt++) {
      request(&x);
      requests++;
      collect(&x, attempt == 0);
      if(x.want) {
        continue;  // ask again for what is missing
      }
      if(!x.auth || block_mac_ok(&x)) {
        break;
      }
      // The block MAC doesn't match: fetch the whole block again (spec/08)
      DPRINTF("OEPL2 img: block %lu MAC mismatch\n", (unsigned long)block);
      x.want = x.all;
      x.have_mac = false;
    }
    if(attempt == ATTEMPTS) {
      DPRINTF("OEPL2 img: block %lu failed\n", (unsigned long)block);
      ok = false;
      break;
    }
    // Into flash, with the radio still on: the AP waits for our next request
    if(!sink(block << OEPL2_BLOCK_SHIFT, x.buf, x.len)) {
      DPRINTF("OEPL2 img: storing block %lu failed\n", (unsigned long)block);
      ok = false;
    }
  }
  free(x.buf);
  uint32_t ms = oepl2_ms() - t0;
  DPRINTF("OEPL2 img: %s, %lu bytes (%s) in %lu ms, %lu requests\n", ok ? "ok" : "FAILED",
          (unsigned long)r->size, x.auth ? "authenticated" : "encrypted", (unsigned long)ms, (unsigned long)requests);
  return ok;
}
