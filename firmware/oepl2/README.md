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
  timeout, or 120 s, and the driver carries on. (Not yet confirmed on the tag with a log: in the one test at
  1.93 V, the tag drew a steady 4.3 mA and sent nothing for the 6 minutes the supply stayed low, then came back and
  refreshed normally within 30 s of the supply returning.)
- **A stuck panel at a low supply seems to draw about 4.3 mA without a break.** That would empty a coin cell in days,
  so the low-battery guard must stop the tag before it gets there. The controller stays stuck after the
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

**NiMH cells** (battery type 1, the BATTERY command, spec/06 "Battery type"): the low-battery flag is set below 2350 mV
at rest instead (two NiMH cells give about 2.4 V for most of their charge); the two limits with the radio on stay the
same. The tag keeps the type in NVM3, also through an unpair, and reports it in identify TLV 19
(`oepl2_battery.h`).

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

## Energy (PPK2 at 3.0 V, no debugger connected)

Measured on 0401/0402, 2.9" BWR, a 30 s check-in interval, one AP at -40 dBm. A debug probe that has once been
connected keeps the EFR32's debug logic powered through sleep (milliamps) until a power cut. So measure after a power
cut, with the SWD cable off.

| what | time | charge | notes |
|---|---|---|---|
| asleep | | 2.85 µA | median of the quiet 100 ms blocks |
| check-in, nothing new | 21 ms | 54 µC | peak 15 mA; mean of about 40 |
| picture, zlib 1 KB (12 parts) | 0.5 s | 3.3 mC | check-in, transfer, slot erase and write |
| picture, raw 16 KB (185 parts) | 1.7 s | 9.6 mC | the same; so about 0.42 mC per KB over the air |
| refresh (full, BWR) | 21 s | 75 mC | 3.5 mA on average, peaks to 100 mA |
| check-in after a picture | 0.1 s | 0.12 mC | reports it on screen |
| LED flash, white, level 15, 15 ms | 25 ms | 180 µC | all three LEDs; a pattern of one flash per second costs about 180 µA while it runs |
| start-up | 42 s | 152 mC | scan, identify, boot screen, the picture again |
| firmware update, 136 KB | 43 s | 177 mC | transfer (13 s) and the "FWU" screen |
| ... and the install | 42 s | 154 mC | bootloader, start-up (boot screen) |

Average with nothing to do: 4.62 µA at a 30 s interval (2.85 µA + 54 µC / 30 s). For an estimate:

```
average_uA = 2.85 + 54 / interval_s + pictures per day x (78 000 + KB per picture x 420) / 86 400
mAh/year   = average_uA x 8.766
```

(78 000 µC per picture: the refresh and about 3 mC of fixed cost for the transfer.) The tag sends these figures in
identify TLV 12 (asleep, a check-in) and TLV 1A (per KB, per picture, the refresh), so a coordinator can make this
estimate itself; the refresh only on this panel, where it was measured. Examples, with zlib pictures of
about 1 KB: a 300 s interval and one picture a day: 3.0 + 0.9 = about 3.9 µA, 34 mAh a year. A 30 s interval and
ten pictures a day: 4.6 + 9.1 = about 13.7 µA, 120 mAh a year. A CR2450 is rated at about 600 mAh, but gives less under
the refresh's current peaks and in the cold.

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
