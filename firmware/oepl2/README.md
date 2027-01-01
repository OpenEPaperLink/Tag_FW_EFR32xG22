# OEPL2 on the EFR32xG22 tags

This folder is the OEPL2 application for this firmware. OEPL2 is the secure protocol in
[OEPL2_Protocol](https://github.com/OpenEPaperLink/OEPL2_Protocol). It replaces the OEPL1 application and radio
(`oepl_app.c`, `oepl_radio.c`, which are still on `main`). It uses the rest of this firmware as it is: the display
drivers, the drawing code, NVM3 storage, the image and firmware-update slots, the LED and the hardware set-up. Every
file names the spec chapter it implements and the reference code it follows (mostly the nRF52811 tag's `main2.cpp`).

- Build: as the repository's own firmware. The OEPL2 update file is made by `make_ota.sh`, and its release
  manifest by `make_manifest.py`.
- Identity: OTA type `oepl2-efr32xg22-OEPL_UNI`, build `OEPL_UNI`, versions `04xx`. The identify packet announces
  everything the coordinator needs, FW_MAX (identify TLV 18) included. So a coordinator needs nothing specific to this
  tag (OEPL2_Coordinator 2.7.1 or later).

## Measured on a Solum 2.9" BWR (EFR32BG22, SSD panel)

The results below come from a PPK2 supplying the tag, a J-Link, the coordinator's logs, a webcam and, where needed,
a test build that logs over RTT.

### Supply voltage

Each step was a new picture (flash write plus full refresh), with the supply set by the PPK2 while the tag ran.

| supply, measured by the tag | picture stored in flash | refresh |
|---|---|---|
| 2.35, 2.14 and 2.05 V | yes | normal: 21.4 s, full contrast |
| 1.99 V | yes | normal: 21.4 s, full contrast |
| 1.93 V | yes | **fails**: black comes out grey, red pale pink, and BUSY never goes low |

- **The SoC and the flash** kept working at every step.
- **The panel** needs about 1.95 V or more. Below that its charge pump can't complete a refresh.
- **Steven's `oepl_display_driver_wait_busy()` used to wait for BUSY without a real limit**: when its timeout passed
  it printed a message and kept waiting. So a refresh that failed hung the tag. It now gives up after twice its
  timeout, or 120 s, and the driver carries on. The controller stays stuck after the
  supply comes back too; only a power cut of about 15 s clears it. On a dying coin cell this can happen during a
  refresh, because the refresh draws more current than the guard's measurement with the radio on.

### The low-battery guard (spec/04 "6. Battery")

This is the nRF52811 tag's guard, with a higher empty limit (2100 mV instead of 2000 mV) because of this panel. The supply is measured at rest and with the receiver on, at boot and every 4 hours,
and reported in CHECKIN TLVs 10 and 08.

| with the radio on | state (TLV 08) | the tag |
|---|---|---|
| 2200 mV or more | 0 normal | everything |
| below 2200 mV | 1 | refuses firmware updates (the coordinator refuses to queue them) |
| below 2100 mV, twice | 2 empty | one last check-in that says so, then no radio, display or flash; a look once a day, and a restart at 2200 mV |

Tested from the PPK2, with the empty limit still at 2000 mV: 2959 mV normal; 2084 mV state 1; 1904 mV while running
gave the last check-in and then silence; 1.95 V at power-on stayed silent from the start, with nothing written. Back at 2.6 V the tag restarted by
itself. While empty it sleeps (its PC sits in WFI). At rest, below 2450 mV, the low-battery flag is set, and
firmware and LED patterns are refused (LED state 3).

The first empty limit, the nRF tag's 2000 mV, was only about 50 mV above where this panel stops refreshing (see
above). So it is 2100 mV here. If a refresh still fails, the busy wait gives up after a limit (see "Supply voltage"),
and the tag keeps working.

### Other results

- **Buttons:** the left button is button 2 (PA5), the right one button 1 (PB1) in this board config. Each press is
  reported in one check-in (TLV 05), also when pressed during a refresh (then just after it). Bounces, the release
  and further presses within 5 s are ignored.
- **NFC field:** wakes the tag (wake reason 3, field-detect pin).
- **Fail-over:** with the tag's AP switched off, it was on another AP after 90 s, at a 30 s interval (three missed
  rounds, then a scan).
- **zlib pictures:** the test card went as 1016 bytes instead of 16128. Drawing one takes the heap to 15.8 KB of its
  19.6 KB: two inflate streams (one per plane), each with a 4 KB window. So the tag announces wbits 12; an 8 KB
  window would not fit. The display code keeps a picture's draw items until the next draw, and for zlib that is
  about 13 KB. So the block fetch releases them first (pictures and firmware).
- **Firmware updates through Steven's bootloader:** 134 KB in 11 to 14 s. A file too big for the tag is refused by
  the coordinator; a damaged one by the tag, which keeps running.
- **Power cuts during an update** (the supply at 0 V): during the transfer, the tag restarted on its old firmware,
  and the coordinator sent the file again. Between the transfer and the install, it kept the old firmware, and the
  coordinator noted "not applied". At 0.5, 3.0 and 5.5 s into the bootloader's install (about 6.5 s), the bootloader
  installed again at power-on. The picture stayed each time.

## Test builds

These can be set on the build's command line (`EXTRA_CDEFS` in a local build script) and keep their normal values
otherwise:

| define | normal | for |
|---|---|---|
| `BATT_PERIOD_S` | 14400 (4 h) | how often the battery is measured |
| `EMPTY_SLEEP_MS` | 86400000 (24 h) | how often an empty tag looks at its supply |
| `LOAD_EMPTY_MV`, `LOAD_UPDATE_MV` | 2100, 2200 | the guard's limits |
| `OEPL2_FW_VERSION` | see `oepl2_ident.h` | a second version for update tests |
| `OEPL2_ZLIB_WBITS` | 12 | the zlib window announced |

An RTT test build (debug output to RTT in blocking mode) stops as soon as its buffer is full and no debugger is
reading. Never leave one on a tag that runs unattended.
