/******************************************************************************
 * OEPL2 firmware updates over the air, through the existing Gecko bootloader
 * and its storage slot in the external flash.
 *
 * Spec: OEPL2_Protocol spec/10-firmware-update.md.
 * Reference: the nRF52811 M3 tag's ota.cpp (otaCheck(), otaApply()); here the
 * staging, the check of the image's structure and the installation are the
 * Gecko bootloader's, as with Steven's OEPL1 updates (oepl_nvm.c oepl_fwu_*).
 *
 * The update file is a GBL file (Silicon Labs' bootloader format), LZMA
 * compressed as Steven's OTA files are (build_all.sh), so it fits the 236 KB
 * slot. Its metadata tag, which GBL keeps uncompressed, carries the OEPL2
 * marker `OEPL2-FW/<build>/<version>\0` (spec/10): the coordinator finds it
 * there, and so does the tag (oepl2_ota_check()).
 *****************************************************************************/
#ifndef OEPL2_OTA_H
#define OEPL2_OTA_H

#include <stdbool.h>
#include <stdint.h>

#include "oepl2_image.h"

#ifdef __cplusplus
extern "C" {
#endif

/// The largest firmware file this tag takes: the bootloader's storage slot
/// (identify TLV 18 FW_MAX, spec/07). 0 when the bootloader doesn't answer.
uint32_t oepl2_ota_slot_size(void);

/// Fetch a firmware file (IMAGE type F1) into the bootloader's slot. The
/// radio must be on. True when every block arrived and was written.
bool oepl2_ota_fetch(const oepl2_image_req_t* r, const uint8_t ap[8], const uint8_t ka[16]);

typedef enum {
  OEPL2_OTA_OK,          ///< a valid image for this build, another version: apply it
  OEPL2_OTA_SAME,        ///< this very build and version: "already running"
  OEPL2_OTA_OTHER_BUILD, ///< refused: another build (unless forced)
  OEPL2_OTA_BAD,         ///< refused: not a valid GBL file, or no OEPL2 marker
} oepl2_ota_result_t;

/// Check the staged file (spec/10 step 3): the bootloader verifies it (GBL
/// structure, CRC, application info), and its metadata must be our marker.
oepl2_ota_result_t oepl2_ota_check(bool force);

/// Hand the staged file to the bootloader, which installs it and reboots.
/// Returns only when that failed.
void oepl2_ota_apply(void);

#ifdef __cplusplus
}
#endif

#endif // OEPL2_OTA_H
