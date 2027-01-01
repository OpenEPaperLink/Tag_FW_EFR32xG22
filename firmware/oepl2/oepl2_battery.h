/***************************************************************************//**
 * @file oepl2_battery.h
 * @brief OEPL2: the battery limits, per battery type
 *
 * The tag measures its supply at boot and every 4 hours (spec/04 "6. Battery"),
 * at rest and with the radio on, and compares it with these limits:
 *  - at rest below the low limit: the low-battery flag and icon; an LED
 *    pattern is refused;
 *  - with the radio on below LOAD_UPDATE_MV: no firmware updates (CHECKIN
 *    TLV 08 state 1);
 *  - with the radio on below LOAD_EMPTY_MV: empty (state 2): one last
 *    check-in, then no radio, display or flash until LOAD_REVIVE_MV, measured
 *    once a day.
 *
 * Battery types (BATTERY command, spec/06 "Battery type"): the coordinator can
 * tell the tag what cells it runs on. Only the low limit depends on it: two
 * NiMH cells give about 2.4 V for most of their charge, where two alkaline or
 * a lithium coin cell are nearly empty, so with the primary cells' 2450 mV
 * the icon would be on for most of a NiMH charge. The two limits with the
 * radio on stay the same for every type: they are about what the chip, the
 * flash and the panel need, and 1.0 V a cell (2 V) is where NiMH cells should
 * stop anyway.
 *
 * Identify TLV 19 reports these (oepl2_ident.c).
 ******************************************************************************/
#ifndef OEPL2_BATTERY_H
#define OEPL2_BATTERY_H

#include <stdint.h>

/// The battery types this firmware takes: OEPL2_BATT_PRIMARY (0, the
/// default) and OEPL2_BATT_NIMH (1), as in oepl2_defs.h
#define OEPL2_BATT_TYPES 2

/// The low-battery limit at rest, in mV, for battery type t (an unknown type
/// counts as type 0)
static inline uint16_t oepl2_batt_low_mv(uint8_t t)
{
  return t == 1 ? 2350    // NiMH
                : 2450;   // primary cells (as the nRF tag and OEPL1)
}

// With the radio on. Empty is 2100 mV here (the nRF tag: 2000): the 2.9" SSD
// panel stops refreshing below about 1.95 V, and a refresh draws more than
// this measurement with only the receiver on (firmware/oepl2/README.md).
// Test builds can set the first two on the command line (README "Test builds").
#ifndef LOAD_UPDATE_MV
#define LOAD_UPDATE_MV 2200   ///< below this: no firmware updates
#endif
#ifndef LOAD_EMPTY_MV
#define LOAD_EMPTY_MV  2100   ///< below this: empty, the tag switches off
#endif
#define LOAD_REVIVE_MV 2200   ///< an empty tag starts again above this

#endif // OEPL2_BATTERY_H
