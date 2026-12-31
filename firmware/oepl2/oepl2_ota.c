/******************************************************************************
 * OEPL2 firmware updates through the Gecko bootloader, see oepl2_ota.h.
 *
 * Spec: OEPL2_Protocol spec/10-firmware-update.md.
 * Reference: the nRF52811 M3 tag's ota.cpp for the steps; the bootloader
 * calls are the ones Steven's oepl_nvm.c makes (oepl_fwu_check(),
 * oepl_fwu_apply()), whose staging functions are used as they are.
 *****************************************************************************/
#include "oepl2_ota.h"

#include <stdio.h>
#include <string.h>

#include "btl_interface.h"
#include "btl_interface_storage.h"

#include "oepl2_ident.h"
#include "oepl_hw_abstraction.h"
#include "oepl_nvm.h"

#define DPRINTF(...) oepl_hw_debugprint(DBG_APP, __VA_ARGS__)

// The marker every OEPL2 tag firmware carries (spec/10): build and version.
// In the GBL file it is the metadata tag (make_ota.sh puts it there); it is
// also kept in the firmware itself, for anyone looking at a flash dump.
static const char marker_prefix[] = "OEPL2-FW/" OEPL2_BUILD "/";
__attribute__((used)) const char oepl2_fw_marker[] = "OEPL2-FW/" OEPL2_BUILD "/";

uint32_t oepl2_ota_slot_size(void)
{
  BootloaderStorageSlot_t slot;
  uint32_t size = 0;
  oepl_hw_flash_wake();
  if(bootloader_init() == BOOTLOADER_OK) {
    if(bootloader_getStorageSlotInfo(0, &slot) == BOOTLOADER_OK) {
      size = slot.length;
    }
    bootloader_deinit();
  }
  oepl_hw_flash_deepsleep();
  return size;
}

// -----------------------------------------------------------------------------
//                                   Staging
// -----------------------------------------------------------------------------
// Blocks go to the slot with Steven's oepl_fwu_write(), in 4 KB blocks in
// order, the same unit as an OEPL2 transfer block.
static bool fwu_sink(size_t offset, const uint8_t* data, size_t len)
{
  return oepl_fwu_write(offset / OEPL2_BLOCK_SIZE, data, len) == NVM_SUCCESS;
}

bool oepl2_ota_fetch(const oepl2_image_req_t* r, const uint8_t ap[8], const uint8_t ka[16])
{
  if(r->size == 0 || r->size > oepl2_ota_slot_size()) {
    DPRINTF("OEPL2 ota: %lu bytes don't fit the slot\n", (unsigned long)r->size);
    return false;
  }
  // Starts a new download: erases the slot. The "md5" of Steven's record holds
  // the OEPL2 image id (it is not checked here: the transfer authenticated
  // every block, and the bootloader checks the file's CRC).
  if(oepl_fwu_set_metadata(0xFFFF, r->id, r->size) != NVM_SUCCESS) {
    return false;
  }
  return oepl2_image_fetch(r, ap, ka, fwu_sink);
}

// -----------------------------------------------------------------------------
//                                  Checking
// -----------------------------------------------------------------------------
// The GBL metadata, as the bootloader hands it out while it verifies the file
// (same callback as Steven's oepl_fwu_metadata_cb(), but for the longer marker)
static char meta[48];

static void metadata_cb(uint32_t address, uint8_t* data, size_t length, void* context)
{
  (void)context;
  for(size_t i = 0; i < length; i++) {
    if(address + i < sizeof(meta) - 1) {
      meta[address + i] = (char)data[i];
    }
  }
}

oepl2_ota_result_t oepl2_ota_check(bool force)
{
  int32_t status;
  memset(meta, 0, sizeof(meta));

  // spec/10 step 3: "it MUST check that the image fits its chip and carries
  // the marker". The bootloader's verification parses the whole GBL file,
  // checks its CRC and its application information, which covers the first
  // part; the metadata gives the marker.
  oepl_hw_flash_wake();
  status = bootloader_init();
  if(status == BOOTLOADER_OK) {
    status = bootloader_verifyImage(0, metadata_cb);
    bootloader_deinit();
  }
  oepl_hw_flash_deepsleep();
  if(status != BOOTLOADER_OK) {
    DPRINTF("OEPL2 ota: the bootloader refuses the file (%08lx)\n", (unsigned long)status);
    return OEPL2_OTA_BAD;
  }

  // The marker: OEPL2-FW/<build>/<version as 4 hex digits>
  DPRINTF("OEPL2 ota: marker '%s'\n", meta);
  if(strncmp(meta, "OEPL2-FW/", 9) != 0) {
    return OEPL2_OTA_BAD;
  }
  const char* build = &meta[9];
  const char* slash = strchr(build, '/');
  if(!slash) {
    return OEPL2_OTA_BAD;
  }
  bool same_build = (size_t)(slash - meta) == sizeof(marker_prefix) - 2
                    && strncmp(meta, marker_prefix, sizeof(marker_prefix) - 1) == 0;
  if(!same_build && !force) {
    return OEPL2_OTA_OTHER_BUILD;
  }
  // "Same build and same version: already running (acknowledged, not
  // applied). With the force flag a tag MAY install it again" (spec/10).
  unsigned version = 0;
  const char* v = slash + 1;
  if(v[0] == '0' && (v[1] == 'x' || v[1] == 'X')) {
    v += 2;  // spec/10: "a 0x prefix is accepted"
  }
  if(sscanf(v, "%4x", &version) != 1) {
    return OEPL2_OTA_BAD;
  }
  if(same_build && version == OEPL2_FW_VERSION && !force) {
    return OEPL2_OTA_SAME;
  }
  return OEPL2_OTA_OK;
}

void oepl2_ota_apply(void)
{
  // Steven's: records the staged version, then the bootloader installs the
  // file and reboots. Pairing and settings live in NVM3 (0x52000-0x58000),
  // which the application image doesn't cover: they survive (spec/10 step 4).
  oepl_fwu_apply();
}
