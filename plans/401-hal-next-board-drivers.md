# 401 - HAL drivers for the next boards

Status: implemented on `feat/401-hal-next-board-drivers`. Drivers, host tests,
component pages and this plan only. No board wires any of them, so nothing under
`src/` or `include/` changes and no shipped image behaves differently. Hardware
untested: no board carrying these parts is on the bench.

Related: [322](implemented/322-hardware-abstraction.md) (the HAL seam and the
board gap tables), [385](implemented/385-hal-register-verification.md) (the
register verification method this follows), [387](387-lilygo-family-port.md)
and [383](383-hardware-candidates.md) (the boards), [390](390-tbeam-supreme-port.md)
(the merged AXP2101 board backend).

## Why

The next ports are the LilyGO T-LoRa Pager and T-Deck Pro (BQ25896 charger,
BQ27220 gauge, TCA8418 keypad, XL9555), the T-Watch Ultra and the Waveshare
ESP32-S3-Touch-AMOLED-1.75-G (CST9217 touch, AXP2101; the Waveshare adds a
TCA9554), and the T-Watch S3 Plus (AXP2101 charge current and DCDC3). The board
support library drives none of the four new parts, and the AXP2101 driver lacks
the charger and converter registers those boards need. Board PRs should only
wire drivers, so the drivers land first, each against a fake that honours the
part's own bus rules.

## Design

Every driver follows `lib/hal/CLAUDE.md`: pure C++17, I/O through
`RegisterBus` or a driver `Port`, the document identity in the file header, a
section next to every register, expected values in the test taken from the
datasheet, and no retries inside the driver unless the document or the vendor
protocol calls for one. The retry policy of each driver is stated in its header.

### BQ25896 (`lib/hal/BQ25896.{h,cpp}`)

TI SLUSC76C, July 2015, revised May 2018. Probe (REG14 PN 000 and DEV_REV 10),
watchdog disable, input current limit (REG00), charge current (REG04), charge
voltage (REG06), battery monitor start, stop and busy (REG02), one five-byte
monitor read of REG0E to REG12, status (REG0B) and the two-read fault sequence
(REG0C), and ship mode (REG09).

Watchdog: disabled, not kicked. Section 9.3.1 says an expiry reloads every
register but IINLIM, VINDPM, VINDPM_OS and the three BATFET bits, so ICHG goes
back to 2048 mA and VREG to 4.208 V with no event. A kick would need a writer
that never misses 40 s; a missed kick is silent and lands on the unsafe values
for a 1500 mAh cell. `disableWatchdog()` writes WATCHDOG = 00 and nothing else,
and a board calls it first because the first write starts the timer.

Ship mode is refused while REG0B reports an input, because adapter insertion is
an exit (section 9.2.10.2) and the system stays supplied through the converter.
REG02 FORCE_DPDM and REG09 FORCE_ICO are written 0 by every read-modify-write of
their registers, so a read that catches either command running does not restart
it. TS: the register map has no bit that detaches TS from the charger, so the
driver can only decode NTC_FAULT; a board biases TS in hardware.

### TCA8418 (`lib/hal/TCA8418.{h,cpp}`)

TI SCPS215G, revised June 2018. `begin(rows, columns)` writes KP_GPIO1 to 3 and
CFG = OVR_FLOW_M | OVR_FLOW_IEN | KE_IEN, unlocks a keypad a previous owner
locked, drains stale events and clears INT_STAT. `read()` is the section
8.3.1.3 procedure. `decode()` is pure. Every access is one byte.

The overflow erratum (section 8.6.4.1) is the reason OVR_FLOW_M is set: the
overflow interrupt needs both bits, so OVR_FLOW_IEN alone would leave the
decoded overflow flag unreachable. Unused pins keep their reset state, GPIO
inputs with pull-ups, no FIFO events and no interrupt, so no GPIO mode is
written; a board that shares the chip pulses RESET first.

### TCA9554 (`lib/hal/TCA9554.{h,cpp}`)

TI SCPS233E, revised February 2017. Input, output, polarity and configuration
registers, set and read a pin, the XL9555 pattern on one port. The output level
is written before the direction because the output register powers up at 1.
The fake uses a new `FIXED` address mode: the command byte never increments
(sections 8.6.3.1.1 and 8.6.3.1.2), so any multi-byte access is a misuse.

### CST9217 (`lib/hal/CST9217.{h,cpp}`)

Two sources. The Hynitron datasheet V1.0 (10 pages, 2022-08-11) gives the bus,
the 0x5A default address, Tbuf 20 us and the reset timing (sections 10.2, 10.4,
10.5) and has no register map. The register protocol, the frame layout, the
chip type values and the 10 ms and 200 ms waits come from SensorLib
`TouchDrvCST92xx` at commit 93d109d330a3b212b0a61236bbfcb1959df66f06 and are
marked VENDOR-CODE-DERIVED in the header, in the constant block and in the 13
Citation gaps rows of `docs/components/cst9217.md`.

The driver has its own `Port` because registers are 16 bits. `reset()`,
`identify()`, `read()`, `sleep()` and the pure `decodeFrame()`. Every packet
waits Tbuf first. Departures from the vendor code, each recorded on the page:
the reset wait is TRON (100 ms) rather than 30 ms; every `identify()` exit
ends with a reset so the part returns to dynamic mode rather than staying in
command mode; a bad checkcode is retried with a fresh reset; a mode command is
never sent after a failed handshake. The checks keep the vendor order, firmware
word first. `identify()` is bounded at 434.3 ms and the test pins that spend
exactly for a failing part. An acknowledged frame that reports zero points is no
data, as the vendor decoder treats it (`.cpp` lines 75 to 81): the read still
acknowledges the frame and replaces the previous sample with an invalid empty
one. A cover gesture stays valid with no points, because it returns before the
count check.

### AXP2101 additions (`lib/hal/AXP2101.{h,cpp}`)

`setChargeCurrent()` (REG 62), `setDcdcVoltage()` for DCDC3 (REG 84) and DCDC4
(REG 85), `disableTsPin()` (REG 50 bit 4 and bits 3:2, then REG 30 bit 1) and
`enableBatteryMonitor()` (REG 30 bit 0, REG 18 bit 3). Each register was read in
revision 1.0 and again in revision 1.4 and the pages diffed. The new code is
appended to the end of both files so every existing line citation stays valid.

## Deviations from the brief, with reasons

- AXP2101 REG 84: revision 1.4 withdrew DCDC3's 1.6 to 3.4 V range (codes 88 and
  above reserved, feature list and electrical table end at 1.54 V, history entry
  "Update description of DCDC3"). The driver follows 1.4 and refuses above
  1540 mV, so it cannot set the early T-Watch S3 GNSS rail to 3.3 V on DCDC3.
  That board revision must settle the range on the part; open row C-19e on
  `docs/components/axp2101.md`.
- AXP2101 REG 85 is included: the T-Watch S3 LS550G variant needs DCDC4 at
  0.85 V, and the encoding shares the DCDC3 code path.
- `setDcdcVoltage()` refuses a protected rail, matching the protected-rail
  rule for switching.
- `batteryVoltage()` is unchanged. It could refuse when REG 30 bit 0 is clear,
  as `batteryPercent()` does for the gauge, but the merged T-Beam backend calls
  it, and this PR wires nothing. `enableBatteryMonitor()` is the call a board
  makes; the T-Beam board follow-up should add it.
- No TCA8418 GPIO API: unused pins are safe at their reset state, and no board
  in scope uses a TCA8418 GPIO.
- No BQ25896 watchdog kick: disabling is the safer contract (above).
- The BQ25896 document is SLUSC76C. SLUSBX0 is not the number on TI's bq25896
  datasheet.

## Implementation state

| Item | State | Evidence |
| :--- | :--- | :--- |
| BQ25896 driver and page | done | `lib/hal/BQ25896.cpp`, `docs/components/bq25896.md` |
| TCA8418 driver and page | done | `lib/hal/TCA8418.cpp`, `docs/components/tca8418.md` |
| TCA9554 driver and new page | done | `lib/hal/TCA9554.cpp`, `docs/components/tca9554.md`, indexed in `docs/components/README.md` |
| CST9217 driver and page | done | `lib/hal/CST9217.cpp`, `docs/components/cst9217.md` |
| AXP2101 additions | done | `lib/hal/AXP2101.cpp`, rows 18 to 24 on `docs/components/axp2101.md` |
| Host tests | done | `tests/host/hal_drivers_test.cpp`, 436 checks |
| Citation gate pin | done | `tests/test_check_datasheet_citations.py`: (81, 65, 16) from (35, 32, 3) |
| Board wiring | not in scope | the board PRs |
| Hardware validation | not done | no board on the bench |

The host test was mutation checked by hand: removing the TRON wait, the Tbuf
wait, the REG 84 range limit, OVR_FLOW_M, the FORCE_DPDM mask or the
OVR_FLOW_INT clear, or moving the watchdog mask or the polarity register, each
fails at least one case.

## Review follow-up

An independent pre-push review of `fb700c4b` matched the constants and found no
blocker. Its findings, each verified against the document and fixed in the
follow-up commit:

| Finding | Verified | Fix |
| :--- | :--- | :--- |
| `stopConversion()` left CONV_START out of the write mask; during a continuous conversion REG02 reads 0xD1 and the write-back 0x91 starts a one-shot | yes, Table 8: CONV_START stays high during a conversion | CONV_START masked and written 0; the case starts from 0xD1 and fails without the fix |
| The watchdog order was documented, not enforced | yes, section 9.3.1 | the three charge setters read REG07 and refuse unless WATCHDOG is 00; `watchdogDisabled()` added; header and page say a charger POR re-enters default mode, WATCHDOG_FAULT reads 1 only there, and a backend re-checks and re-applies. IINLIM survives an expiry but is gated too, as decided |
| REG09 PUMPX_UP and PUMPX_DN were written back in `shipMode()` | yes, Table 15: both return to 0 after the sequence | both masked and written 0 |
| A failed TCA8418 INT_STAT clear dropped events already popped | yes | the events are delivered with `Batch::clearFailed`; the next read clears the latch |
| CST9217 checked the checkcode before the firmware word | yes, SensorLib `.cpp` lines 371 to 383 | the vendor order is restored, so a blank part fails at once |
| CST9217 left command mode only on success | yes | every `identify()` exit ends with a reset; the bound is 434.3 ms either way |
| AXP2101 rev 1.0 is self-inconsistent at 3.40 V | yes, section 6.13.2.72: 19 steps from code 88 end at 106, the table labels 107 | noted in `AXP2101.h` and row 22 of `axp2101.md` |

The host test grew from 421 to 436 checks, and each fix was mutation checked:
reverting it fails at least one case.

## Gates

Run on this branch before commit:

- Host build of `hal_drivers_test` and `ctest` in the host build directory.
- `sh tools/run_sanitized_host_tests.sh --clean`.
- `python3 tools/check_datasheet_citations.py --verbose`: 81 tokens, 65 cited,
  16 page gaps, 0 errors.
- `python3 tools/check_doc_citations.py`.
- `python3 tools/pre_review.py --base origin/master`.
- `FURBLE_VERSION=dev FURBLE_TEST=0 pio run -e lilygo-tbeam-supreme`, which
  compiles `lib/hal` for xtensa.

## Facts still unverified

- The whole CST9217 register protocol (rows 10 to 17 of its page).
- Whether DCDC3 drives 1.6 to 3.4 V on shipping AXP2101 silicon.
- What the AXP2101 charger does with an open TS in thermistor mode.
- Whether BQ25896 BATFET_DIS set with an adapter present holds after removal.
- The Pager and T-Deck Pro TS networks, ILIM straps and keyboard matrices.
- The Waveshare 1.75-G touch part (CST9217 or FT3168) and its EXIO wiring.
