/******************************************************************************
 * The OEPL2 identify packet, see oepl2_ident.h.
 *
 * Spec: OEPL2_Protocol spec/07-identify.md (TLVs, features, sending it).
 * Reference: the nRF52811 M3 tag's ident.cpp. Only the TLVs for what this
 * firmware already does are sent: no refresh modes, NFC content, names,
 * labels or setup reports.
 *****************************************************************************/
#include "oepl2_ident.h"

#include "oepl2_battery.h"
#include "oepl2_store.h"

#include <stdio.h>
#include <string.h>

#include "oepl2_defs.h"
#include "oepl2_net.h"
#include "oepl2_ota.h"
#include "oepl2_led.h"
#include "oepl_efr32_hwtypes.h"
#include "oepl_hw_abstraction.h"
#include "oepl-definitions.h"

// spec/07 "Sending it": parts of at most 80 bytes, up to 8 parts
#define PART_MAX 80
static uint8_t blob[200];
static uint8_t blob_len;

static void tlv(uint8_t type, uint8_t len, const void* v)
{
  if((size_t)blob_len + 2 + len > sizeof(blob)) {
    return;  // can't happen with the TLVs below (about 125 bytes)
  }
  blob[blob_len++] = type;
  blob[blob_len++] = len;
  memcpy(&blob[blob_len], v, len);
  blob_len += len;
}

/**************************************************************************//**
 * Quarter turns from the picture into the display buffer, per OEPL hardware
 * type: OpenEPaperLink's "rotatebuffer" (resources/tagtypes), the value the
 * OEPL1 access points already used to rotate pictures for these very tags.
 * The table is the nRF52811 M3 tag's quarterTurns(), which covers the same
 * Solum M3 types; checked on this firmware with a test picture on the 2.9"
 * (type 0x33).
 *****************************************************************************/
static uint8_t quarter_turns(uint8_t hwid)
{
  switch(hwid) {
    case 0x29: case 0x2A: case 0x2B: case 0x2C: case 0x2F: case 0x31: case 0x32: case 0x33: case 0x40:
    case 0x45: case 0x46: case 0x47: case 0x4B: case 0x4E: case 0x4F:
      return 3;
    case 0x2D: case 0x2E: case 0x38:
      return 2;
    case 0x44: case 0x48:
      return 1;
    default:
      return 0;
  }
}

void oepl2_ident_picture(uint16_t* width, uint16_t* height, uint8_t* turns, uint8_t* planes)
{
  oepl_efr32xg22_displayparams_t d;
  memset(&d, 0, sizeof(d));
  oepl_efr32xg22_get_displayparams(&d);
  *turns = quarter_turns(oepl_hw_get_hwid());
  // The buffer is xres_working bits wide (a scan line, as the drawing code
  // reads a full-screen image) and yres_working lines high. With an odd
  // number of turns the picture is the other way round.
  *width = (uint16_t)((*turns & 1) ? d.yres_working : d.xres_working);
  *height = (uint16_t)((*turns & 1) ? d.xres_working : d.yres_working);
  *planes = (d.have_thirdcolor || d.have_fourthcolor) ? 2 : 1;
}

uint8_t oepl2_ident_colors(void)
{
  oepl_efr32xg22_displayparams_t d;
  memset(&d, 0, sizeof(d));
  oepl_efr32xg22_get_displayparams(&d);
  return d.have_fourthcolor ? 4 : d.have_thirdcolor ? 3 : 2;
}

// Build the TLV list (spec/07 "TLVs")
static void build(void)
{
  uint8_t b[16], turns, planes;
  uint16_t w, h;
  uint8_t caps = oepl_hw_get_capabilities();  // Steven's OEPL1 capability byte
  uint8_t hwid = oepl_hw_get_hwid();

  blob_len = 0;

  // 01: the OEPL hardware type, a fallback for the coordinator
  tlv(OEPL2_ID_HW_TYPE, 1, &hwid);

  // 02: firmware version
  oepl2_wr16(b, OEPL2_FW_VERSION);
  tlv(OEPL2_ID_FW, 2, b);

  // 03 and 04: the picture and how it goes into the buffer:
  // quarter turns, bit order 0 (MSB first), planes, 1 = a set bit is ink
  oepl2_ident_picture(&w, &h, &turns, &planes);
  oepl2_wr16(b, w);
  oepl2_wr16(&b[2], h);
  tlv(OEPL2_ID_SIZE, 4, b);
  uint8_t layout[4] = {turns, 0, planes, 1};
  tlv(OEPL2_ID_LAYOUT, 4, layout);

  // 05: the colours in plane-index order (spec/08: index 1 sets plane 0,
  // index 2 plane 1, index 3 both): white, black, then red (yellow on a
  // black/white/yellow panel), and yellow on a 4-colour panel. That matches
  // the drawing code's colour table (oepl_drawing.cpp: black = BW plane,
  // red = RY plane, yellow = both).
  uint8_t n = oepl2_ident_colors();
  static const uint8_t rgb[12] = {255, 255, 255, 0, 0, 0, 255, 0, 0, 255, 255, 0};
  b[0] = n;
  memcpy(&b[1], rgb, 3u * n);
  if(n == 3 && *((uint8_t*)(USERDATA_BASE + 0x0A)) == 0x02) {
    // Solum colour type 2: black/white/yellow (oepl_efr32_hwtypes.c reads
    // this byte too, for have_thirdcolor)
    b[1 + 6] = 255; b[1 + 7] = 255; b[1 + 8] = 0;
  }
  tlv(OEPL2_ID_COLORS, (uint8_t)(1 + 3 * n), b);

  // 06: image formats: raw 1bpp (bit 0) or raw 2bpp (bit 1), which the
  // drawing code shows from flash as they are; with two planes also zlib
  // (bit 3), which oepl_drawing.cpp inflates from flash while drawing
  // (DATATYPE_IMG_ZLIB_NO_HEADER: OEPL2's zlib stream is always both
  // planes). The third byte is the largest window the coordinator may use,
  // as wbits: 12, a 4 KB window. Drawing opens one stream per plane, each
  // with its own window and about 2.6 KB of buffers. Measured on the 2.9"
  // BWR: the heap peaks at 15.8 KB of its 19.6 KB with a 4 KB window; with
  // 8 KB it would not fit.
  if(planes == 2) {
    oepl2_wr16(b, OEPL2_FMT_RAW2BPP | OEPL2_FMT_ZLIB);
    b[2] = OEPL2_ZLIB_WBITS;
    tlv(OEPL2_ID_FORMATS, 3, b);
  } else {
    oepl2_wr16(b, OEPL2_FMT_RAW1BPP);
    tlv(OEPL2_ID_FORMATS, 2, b);
  }

  // 07: transfer limits: 4 KB blocks (shift 12, the size of Steven's image
  // and FWU block writes), parts of up to 88 bytes, bursts of up to 64 parts
  // (a whole block: the parts go straight from the receive ring into the
  // block buffer), no gap needed, 4 receive buffers.
  uint8_t transfer[5] = {12, 88, 64, 0, 4};
  tlv(OEPL2_ID_TRANSFER, 5, transfer);

  // 08: OTA image type, 0B: build name (spec/10)
  static const char ota[] = "oepl2-" OEPL2_CHIP "-" OEPL2_BUILD;
  static const char build_name[] = OEPL2_BUILD;
  tlv(OEPL2_ID_OTA_TYPE, sizeof(ota) - 1, ota);
  tlv(OEPL2_ID_BUILD, sizeof(build_name) - 1, build_name);
  // 09: where to look for newer firmware (the coordinator only takes firmware
  // for our own OTA type from there, and the user approves the domain first)
  static const char ota_url[] = OEPL2_OTA_URL;
  tlv(OEPL2_ID_OTA_URL, sizeof(ota_url) - 1, ota_url);

  // 0A: features. Only informational ones for what the hardware has: a
  // button (bit 0), an LED (bit 2), temperature (bit 4) and battery voltage
  // (bit 5), which the check-ins report. No command features (REDRAW,
  // MEASURE, STORAGE, ...): this firmware doesn't take those commands.
  uint16_t features = (1 << 4) | (1 << 5);
  if(caps & CAPABILITY_HAS_WAKE_BUTTON) {
    features |= 1 << 0;
  }
  if(caps & CAPABILITY_HAS_LED) {
    features |= 1 << 2;
  }
  oepl2_wr16(b, features);
  tlv(OEPL2_ID_FEATURES, 2, b);

  // 10: which buttons (bit i = button i+1): the two the board config names
  const oepl_efr32xg22_tagconfig_t* cfg = oepl_efr32xg22_get_config();
  uint16_t buttons = 0;
  if(cfg && cfg->gpio && (caps & CAPABILITY_HAS_WAKE_BUTTON)) {
    if(cfg->gpio->button1.port != gpioPortInvalid) {
      buttons |= 1 << 0;
    }
    if(cfg->gpio->button2.port != gpioPortInvalid) {
      buttons |= 1 << 1;
    }
  }
  if(buttons) {
    oepl2_wr16(b, buttons);
    tlv(OEPL2_ID_BUTTONS, 2, b);
  }

  // 11: the LED takes the LED command (spec/06, spec/07): which colours,
  // the longest flash (ms) and the most flashes per pattern. The colours are
  // the channels the board config connects.
  if((caps & CAPABILITY_HAS_LED) && cfg && cfg->led) {
    uint8_t led[3] = {0, OEPL2_LED_MAX_ON_MS, OEPL2_LED_MAX_FLASHES};
    led[0] = (uint8_t)((cfg->led->red.port != gpioPortInvalid ? 1 : 0)
                     | (cfg->led->green.port != gpioPortInvalid ? 2 : 0)
                     | (cfg->led->blue.port != gpioPortInvalid ? 4 : 0));
    if(led[0]) {
      tlv(OEPL2_ID_LED, 3, led);
    }
  }

  // 19: the battery types we take (spec/07, spec/06 "Battery type"): the one
  // in use and the entry length, then per type: type, capacity in mAh (0:
  // not known, this firmware doesn't know the cells), the low-battery limit
  // at rest, and the two limits with the radio on (oepl2_battery.h)
  uint8_t batt[2 + 9 * OEPL2_BATT_TYPES];
  batt[0] = oepl2_store_get_batt();
  batt[1] = 9;
  for(uint8_t t = 0; t < OEPL2_BATT_TYPES; t++) {
    uint8_t* e = &batt[2 + 9 * t];
    e[0] = t;
    oepl2_wr16(&e[1], 0);
    oepl2_wr16(&e[3], oepl2_batt_low_mv(t));
    oepl2_wr16(&e[5], LOAD_UPDATE_MV);
    oepl2_wr16(&e[7], LOAD_EMPTY_MV);
  }
  tlv(OEPL2_ID_BATTERY, sizeof(batt), batt);

  // 12 and 1A: what the tag uses, as measured with a PPK2 at 3.0 V on the 2.9"
  // BWR tag (firmware/oepl2/README.md "Energy"), so the coordinator can
  // estimate how long a battery lasts (spec/07 "Energy estimates").
  // 12: asleep 2.85 uA (as 29 x 0.1 uA), a check-in 54 uC (540 x 0.1 uC)
  static const uint8_t power[3] = {29, 540 & 0xFF, 540 >> 8};
  tlv(OEPL2_ID_POWER, 3, power);
  // 1A: 0.42 mC per KB on air and about 2.8 mC for the rest of a picture
  // (3.3 mC for 1 KB, 9.6 mC for 16 KB, the check-in's 54 uC taken off); the
  // refresh only for the panel it was measured on, the 2.9" with a third
  // colour (384 x 168): 75 mC, mode 0 (this firmware has no refresh modes).
  // Other panels: no refresh entry (not known), rather than a wrong one.
  uint8_t energy[8];
  oepl2_wr16(&energy[0], 420);
  oepl2_wr16(&energy[2], 2800);
  energy[4] = 0;
  if(planes == 2 && ((w == 384 && h == 168) || (w == 168 && h == 384))) {
    energy[4] = 1;
    energy[5] = 0;
    oepl2_wr16(&energy[6], 750);
  }
  tlv(OEPL2_ID_ENERGY, (uint8_t)(5 + 3 * energy[4]), energy);

  // 18: FW_MAX, the largest firmware file we take: the bootloader's storage
  // slot (236 KB on the Solum tags). The coordinator needs it for a chip it
  // has no table entry for (spec/07, spec/10).
  uint32_t fw_max = oepl2_ota_slot_size();
  if(fw_max) {
    oepl2_wr32(b, fw_max);
    tlv(OEPL2_ID_FW_MAX, 4, b);
  }
}

/**************************************************************************//**
 * Send the identify packet (spec/07 "Sending it"), as the nRF52811 tag's
 * identSend():
 * Round 1 sends every part; each later round only the parts the AP's
 * ASSOC_ACK did not list, and the last part again when no ASSOC_ACK came
 * (the AP answers after the last part). Any ASSOC_ACK that echoes a counter
 * of this identify counts, and the masks add up.
 *****************************************************************************/
bool oepl2_ident_send(const uint8_t ap[8], const uint8_t ka[16])
{
  oepl2_frame_t f;
  uint8_t body[2 + PART_MAX], have = 0, all, total, round;
  bool acked = false;

  build();
  total = (uint8_t)((blob_len + PART_MAX - 1) / PART_MAX);
  all = (uint8_t)((1 << total) - 1);
  uint32_t first = oepl2_net_ctr, ctr = 0;  // every part of this identify has a counter from here on

  for(round = 0; round < 3 && have != all; round++) {
    for(uint8_t i = 0; i < total; i++) {
      uint8_t n = (uint8_t)(i == total - 1 ? blob_len - i * PART_MAX : PART_MAX);
      if((have & (1 << i)) && (acked || i != total - 1)) {
        continue;
      }
      // ASSOC body: idx total data (spec/03)
      body[0] = i;
      body[1] = total;
      memcpy(&body[2], &blob[i * PART_MAX], n);
      ctr = oepl2_net_seal(OEPL2_MSG_ASSOC, ap, ka, OEPL2_KEYID_TAG, body, (uint8_t)(2 + n), NULL);
      oepl2_net_send_sealed();
    }
    // ASSOC_ACK: echoCtr(4) mask apRssi apLqi, within 40 ms (spec/03 "Timing")
    acked = false;
    uint32_t t = oepl2_ms();
    while(have != all && oepl2_net_receive(&f, t, 40)) {
      if(f.type != OEPL2_MSG_ASSOC_ACK || memcmp(f.src, ap, 8) != 0
         || !oepl2_net_open(&f, ka, OEPL2_KEYID_TAG) || f.len < 5) {
        continue;
      }
      uint32_t echo = oepl2_rd32(f.body);
      if(echo < first || echo > ctr) {
        continue;  // not about this identify
      }
      have |= f.body[4];
      acked = true;
    }
  }
  printf("OEPL2 ident: %d bytes in %d parts, %s after %d rounds\n", blob_len, total,
         have == all ? "acknowledged" : "NOT acknowledged", round);
  return have == all;
}
