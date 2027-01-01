/******************************************************************************
 * The OEPL2 identify packet: what this tag is and can do.
 *
 * Spec: OEPL2_Protocol spec/07-identify.md.
 * Reference: the nRF52811 M3 tag's ident.cpp (build(), identSend()).
 *****************************************************************************/
#ifndef OEPL2_IDENT_H
#define OEPL2_IDENT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The OEPL2 firmware version (spec/10 "Versions": 2 bytes, written as 4 hex
// digits, each chip with its own range by convention; zbs243 00xx, 88mz100
// 01xx, nrf52811 02xx). Proposed for the EFR32xG22: 04xx.
#ifndef OEPL2_FW_VERSION
#define OEPL2_FW_VERSION 0x0403
#endif

// The largest zlib window the tag inflates (identify TLV 06, third byte;
// spec/07), as wbits: 12 is a 4 KB window. See oepl2_ident.c.
#ifndef OEPL2_ZLIB_WBITS
#define OEPL2_ZLIB_WBITS 12
#endif

// The build and the OTA image type (identify TLVs 0B and 08, spec/10).
// One build serves every EFR32xG22 tag (the panel comes from the user data
// page), like Steven's OTA files, whose metadata says "OEPL_UNI" (fwid.bin).
#define OEPL2_CHIP  "efr32xg22"
#define OEPL2_BUILD "OEPL_UNI"

// Where newer firmware for this tag is published (identify TLV 09, spec/10
// "Where firmware comes from"): this repository's GitHub releases. A
// coordinator looks there for release files named
// oepl2-efr32xg22-OEPL_UNI-<VERSION>.bin (or a manifest.json); until such a
// release exists it finds nothing, and the OEPL1 release files don't match.
#define OEPL2_OTA_URL "https://github.com/OpenEPaperLink/Tag_FW_EFR32xG22"

/**************************************************************************//**
 * The picture as the coordinator should make it, from Steven's display
 * parameters (spec/07 TLVs 03 and 04): width and height as the user sees it,
 * the quarter turns from the picture into the display buffer, and the number
 * of bit planes (1 for black/white, 2 with a colour).
 *****************************************************************************/
void oepl2_ident_picture(uint16_t* width, uint16_t* height, uint8_t* turns, uint8_t* planes);

/// How many colours the display has, white included (for JOIN_REQ)
uint8_t oepl2_ident_colors(void);

/**************************************************************************//**
 * Send the identify packet to the AP (mac `ap`, key `ka`) on the current
 * channel: split into ASSOC parts of up to 80 bytes, resent part by part
 * until the AP's ASSOC_ACK lists them all, at most 3 rounds (spec/07
 * "Sending it"). The radio must be on. True when the AP acknowledged it all.
 *****************************************************************************/
bool oepl2_ident_send(const uint8_t ap[8], const uint8_t ka[16]);

#ifdef __cplusplus
}
#endif

#endif // OEPL2_IDENT_H
