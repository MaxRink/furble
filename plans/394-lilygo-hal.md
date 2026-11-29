# 394 - The LilyGO family as one HAL seam

Status: implemented on `feat/394-lilygo-hal`, not run on a device. Host tests,
firmware builds and simulator scenarios pass; every number below that a bench
must confirm is listed under UNVERIFIED.

Base. This branch stacks on two unmerged branches, merged in commit `4afd1acd`:

- `fix/lilygo-port-review` at `fa2e8d9c` (the LilyGO correctness fixes, plans
  387 and 390 follow-ups);
- `feat/401-hal-next-board-drivers` at `353c6be2` (PR #560: the AXP2101 charge
  current, DCDC3/4, `disableTsPin()` and `enableBatteryMonitor()`, plus four new
  drivers).

The commits after `4afd1acd` are this plan's own, so they move with
`git rebase --onto` once those two land.

Related: [387](387-lilygo-family-port.md) (the family seam and the T-Deck and
T-Watch Ultra ports), [390](390-tbeam-supreme-port.md) (the T-Beam port and its
AXP2101 backend), [401](401-hal-next-board-drivers.md) (the driver additions
this uses), [322](implemented/322-hardware-abstraction.md) (the `lib/hal`
seams).

## Why

The review of the merged LilyGO ports (R1 S4, S5, S11 and "making the next
LilyGO board cheap", R6's power-key latch item) found the family was three
ports sharing a name:

1. Three copies of one I2C `RegisterBus` adapter over `lgfx::i2c`: the Ultra's
   `AxpBus` and `ExpanderBus` in `src/FurbleLilyGoDevice.cpp` and a second
   `AxpBus` in `src/FurblePlatform.cpp`.
2. The T-Beam outside the facts table: its row picked by its panel tier, its
   OLED pins literals in `src/FurbleDisplay.cpp`, its PMIC pins and rail plan
   literals under `FURBLE_HAS_AXP2101_HAL`. A second 128x64 board would have
   taken the T-Beam's row, pins and rails.
3. A power backend that hardcoded the T-Beam, so the Ultra, which has the same
   AXP2101, had no battery, no power-off and no power key. With one input it
   could select but not move focus.
4. No TS-pin or ADC decision, and the AXP2101 power-key latch never cleared at
   boot, so the first poll could report a click made before the boot.

The goal is that the next boards (T-Watch S3 Plus, T-LoRa Pager, T-Deck Pro,
T-Display S3 AMOLED) cost a facts row and a config, and that the Ultra's power
path is finished.

## Design

### One I2C adapter

`include/FurbleI2c.h` and `src/FurbleI2c.cpp`: `I2c::Device`, a
`HAL::RegisterBus` on the ESP-IDF 5.5 I2C master driver (`driver/i2c_master.h`).

- One attempt per call, every transfer bounded by `TIMEOUT_MS` (20 ms), never
  the driver's "wait forever". The caller owns retries: the PMIC probe makes
  three attempts, a rail step two, the key poll none (the next poll is 20 ms
  away).
- `lastResult()` reports OK, NACK, TIMEOUT, BUS_ERROR or NOT_OPEN. The master
  driver returns `ESP_ERR_INVALID_STATE` for a NACK or SCL timeout inside a
  transaction and `ESP_ERR_TIMEOUT` for a bus it could not take
  (`esp_driver_i2c/i2c_master.c` `s_i2c_transaction_start()` and
  `s_i2c_synchronous_transaction()`), and `ESP_ERR_NOT_FOUND` for a probe NACK
  (`i2c_master_probe()`) `[library: IDF 5.5.3]`.
- One bus per port, created by the first device and joined by the rest; a
  device that names other pins on a used port is refused. The driver's own bus
  lock serialises transfers between tasks.
- The default clock source on the ESP32-S3 is XTAL
  (`soc/esp32s3/include/soc/clk_tree_defs.h` `I2C_CLK_SRC_DEFAULT =
  SOC_MOD_CLK_XTAL`) `[library: IDF 5.5.3]`, so DFS never moves SCL and the
  driver takes no PM lock. The CLAUDE.md DFS rule is met.
- The header names no ESP-IDF type, so the coupling ratchet's public-header scan
  stays flat and a host test reads it.

Users: the AXP2101 on the T-Beam and the Ultra, the Ultra's XL9555 and the
T-Deck keyboard (`receive()`, a plain read with no register byte). The T-Beam
OLED stays on M5GFX's `Bus_I2C`, which needs `lgfx::i2c`; it is on port 0 and
the T-Beam PMIC on port 1, so no port has two owners. M5Unified opens no bus on
these images: the StampS3 pin table gives In_I2C no pins, so `_begin()` calls
`In_I2C.setPort(I2C_NUM_MAX, ...)` and only `setPort()`s Ex_I2C, which nothing
begins (`M5Unified.cpp` `_begin()`, `_begin_rtc_imu()`) `[library: M5Unified]`.
The linked images carry `i2c_new_master_bus` and no legacy `i2c_driver_install`
or `check_i2c_driver_conflict`, checked in the T-Beam ELF, so ESP-IDF's
legacy-versus-new driver abort cannot fire.

### The T-Beam in the facts table

`include/FurbleBoardCaps.h` derives `FURBLE_LILYGO_ROW` (a `LilyGo::BoardId`,
-1 elsewhere) from the build macro, and that header stays the only file that
reads a LilyGO board macro. `FURBLE_LILYGO_BOARD` now covers the T-Beam, so
`FURBLE_HAS_OWN_PANEL` is that one macro. `facts()` and
`Board::compiledProfile()` both key on the row id; no panel tier names a board
any more.

The facts row gained what the T-Beam needed:

- `PanelKind::SH1106_I2C`, whose bus is the row's `I2cWiring::bus`, and its
  geometry and column offset in `PanelWiring`.
- `PmicWiring`: the PMIC bus, its address (0 for none) and its rail plan.
- `InputWiring::sideButtonRole` and `pmicKeyRole`, so the same `Buttons` code
  serves the T-Beam (BOOT LEFT, key SELECT) and the Ultra (BOOT SELECT, key
  LEFT).
- `I2cWiring::expanderPanelPin`, so the Ultra's XL9555 panel enable is a fact
  and `powerOn()` has no per-board branch.

The T-Beam's UI arm (`buttonARead`, `buttonPEKRead`, `buttonAbsentRead`) is gone:
it takes the LilyGO input path. `FURBLE_HAS_AXP2101_HAL` stays, as a capability
(the image links the AXP2101 backend) with no pins in it. `FURBLE_PANEL_128X64`
stays as the panel tier the UI and the display class key on. Removed:
`FURBLE_PANEL_LARGE` (no user). `FURBLE_HAS_LILYGO_PMIC` and
`FURBLE_PANEL_502X410` were already gone on the base branch.

### The AXP2101 backend

`include/FurbleAxpPower.h` and `src/FurbleAxpPower.cpp` are pure: a rail plan is
an ordered list of `RailStep {rail, millivolts, on, coldBootOnly, settleMs}`
plus the options `{protectedRails, chargeCurrentMa, detachTsPin, backupCharge,
backupMillivolts, hasGpsRail, gpsRail}`.

`bringUp()`:

1. Probes the identity three times, 2 ms apart. Nothing is written to a part
   that did not identify.
2. Runs every step in order. Each step writes the voltage (when it names one),
   switches the rail and reads the enable bit back, up to two attempts, then
   waits its `settleMs`. A step that never reads back sets its bit in
   `failedSteps` and the plan goes on. The defined state after a NACK mid-plan
   is "the plan minus the failed steps": no step is left half way between the
   eFuse state and the plan's, because every later step is still applied.
3. Applies the options: `enableBatteryMonitor()` (REG 30 bit 0, REG 18 bit 3),
   `disableTsPin()` when the plan says so, the charge current when the plan
   sets one, the backup charger either way, the power key interrupts, and one
   discarded `readPowerKey()`.

The last read is the latch clear R6 found missing. REG 49 bits 3:0 are RW1C with
a "System Reset" reset type (AXP2101 datasheet revision 1.4, 6.13.2.44)
`[datasheet]`: an ESP32 reset, a watchdog or a software restart does not clear
them, so a press latched before this boot, or the release after a soft power
off, would reach the first poll as a phantom click.

`src/FurblePlatform.cpp` keeps only the instance (an `I2c::Device` on the row's
PMIC bus and a driver with the plan's protected mask), the readiness flag, the
50 Hz key poll and the platform entry points: `readBattery()` and
`getBatteryStatus()` through `AxpPower::readBattery()`, `powerOff()` through the
soft power off, and the GPS rail through the plan's `gpsRail` with read-back.
The key poll feeds `LilyGo::Buttons::pmicKey()` and the click count
`getPWRClickCount()` reports.

The PMIC plan runs before `Display::begin()` on both boards, so the panel rail
is up before the panel's first command. A PMIC that does not identify is logged
and the panel is still tried (the T-Beam's existing policy): the Ultra's panel
then draws into a dark rail rather than the image refusing to start.

### The power key as an input

`LilyGo::PmicKeySteps` turns the per-poll REG 49 edge latches into a level and
taps: a falling edge starts a hold, a rising edge ends it, and both in one poll
are a whole press LVGL never saw as a level, so it is a tap and the level is
unchanged. The short and long press latches are not used for navigation; the UI
times a hold itself (`LEFT_LONG_PRESS_MS`, 800 ms), as on every other board.

The Ultra mapping follows what the UI needs. BOOT is SELECT (the brief). The UI
has two directions and a back gesture that lives only on the LEFT role
(`UI::handleLeftLongPress()`), so the power key is LEFT: a click moves the focus
(the encoder group wraps, so every row is reachable), and a hold of 800 ms is
back. RIGHT has no switch and reads released. The T-Beam keeps plan 390's
mapping (BOOT LEFT, key SELECT), now from its row.

## Rail plans

Sources, read on 2026-11-28:

- LS1 LilyGo-LoRa-Series at `5f537f1783933eae79723478c80b69d8c1530b99`,
  `examples/Factory/LoRaBoards.cpp` `beginPower()`, the `T_BEAM_S3_SUPREME`
  branch, and `examples/Factory/utilities.h` T_BEAM_S3_SUPREME:
  https://github.com/Xinyuan-LilyGO/LilyGo-LoRa-Series/blob/5f537f1783933eae79723478c80b69d8c1530b99/examples/Factory/LoRaBoards.cpp
- LS2 the same repository, `schematic/T-Beam-S3-Supreme/T-Beam-S3-Core.pdf`.
- LG1 LilyGoLib at `1189726f8bd76e436ded757ac4e6136889c98740`,
  `src/LilyGoWatchUltra.cpp` `LilyGoUltra::initPMU()` and the power table above
  it, and `src/LilyGoWatchUltra.h` `DEVICE_CHARGE_CURRENT_RECOMMEND`:
  https://github.com/Xinyuan-LilyGO/LilyGoLib/blob/1189726f8bd76e436ded757ac4e6136889c98740/src/LilyGoWatchUltra.cpp
- LG2 the same repository, `schematic/T-Watch Ultra V1.0 SCH 25-07-24.pdf`.
- DS X-Powers AXP2101 datasheet revision 1.4, from lewisxhe/XPowersLib at
  `17132a58605034281a47c4015f0d4fe08de5ac57`, `datasheet/AXP2101_Datasheet_V1.4_en.pdf`;
  the driver also cites revision 1.0.

Tags: `[vendor: LS1]` and so on name the source above; `[inferred]` is a
conclusion no source states; **UNVERIFIED** is listed again below.

### T-Watch Ultra

| Step | Rail | mV | Feeds | Source |
| ---: | :--- | ---: | :--- | :--- |
| 0 | ALDO1 on | 3300 | microSD | `[vendor: LG1]` "SD Card" |
| 1 | ALDO2 on | 3300 | CO5300 panel | `[vendor: LG1]` "Display" |
| 2 | BLDO1 on | 3300 | MIA-M10Q | `[vendor: LG1]` "GPS" |
| 3 | BLDO2 on | 3300 | MAX98357A | `[vendor: LG1]` "Speaker" |
| 4-8 | DCDC2, DCDC3, DCDC4, DCDC5, CPUSLDO off | | unused | `[vendor: LG1]` "UNUSED POWER CHANNEL", power table "Unused" |

Options:

- Protected: DCDC1, "DC1 3.3V ESP32-S3" `[vendor: LG1]`.
- Charge current 500 mA. The vendor sets `DEVICE_CHARGE_CURRENT_RECOMMEND`, 512
  mA, under "the charging current should not be greater than half of the
  battery capacity" `[vendor: LG1]`; the cell is 1100 mAh (plan 387 S11), so
  half is 550 mA. REG 62 steps by 100 mA above 200 mA, 01011b = 500 mA
  `[datasheet: DS 6.13.2.60]`, the step at or below both.
- TS kept. The vendor enables `TS_MEASURE`, "the battery NTC temperature
  detection function" `[vendor: LG1]`, and the schematic routes an NTC net from
  the battery connector to the AXP2101 TS pin `[vendor: LG2]`, so a thermistor is
  fitted and `disableTsPin()` would remove the charger's temperature guard.
  REG 30 bit 1 resets to 1 and REG 50's TS function comes from eFuse
  `[datasheet: DS 6.13.2.29, 6.13.2.46]`; furble writes neither.
- Backup charger on at 3300 mV: `setButtonBatteryChargeVoltage(3300)` and
  `BTN_CHARGE` enabled, "VBACKUP 3.3V RTC Button battery" `[vendor: LG1]`. REG 18
  bit 2 resets to 0 `[datasheet: DS 6.13.2.14]`, so this is a write, not a
  default.
- No GPS rail. BLDO1 stays on, as before this plan.
- Not touched, as before: ALDO3 (radio), ALDO4 (1.8 V sensors) and DLDO1 (NFC),
  which the vendor powers for parts furble does not drive.

The plan runs the vendor's ALDO1, ALDO2, BLDO1, BLDO2 order; the previous code
ran ALDO2 first. The unused-channel cuts are new on the Ultra.

### T-Beam Supreme

| Step | Rail | mV | Cold only | Wait | Source |
| ---: | :--- | ---: | :---: | ---: | :--- |
| 0 | ALDO4 on | 3300 | | | `[vendor: LS1]` "gps" |
| 1 | ALDO3 off | | | | deviation: the vendor turns the SX1262 on (plan 390) |
| 2 | ALDO1 off | | yes | | `[vendor: LS1]` cold-boot "power off and restart ALDO BLDO" |
| 3 | ALDO2 off | | yes | | `[vendor: LS1]` |
| 4 | BLDO1 off | | yes | 250 ms | `[vendor: LS1]` `delay(250)` |
| 5 | ALDO1 on | 3300 | | | `[vendor: LS1]` "Sensor" |
| 6 | ALDO2 on | 3300 | | | `[vendor: LS1]` |
| 7 | BLDO1 on | 3300 | | | `[vendor: LS1]` "Sdcard" |
| 8 | BLDO2 on | 3300 | | | `[vendor: LS1]` |
| 9-11 | DCDC3, DCDC4, DCDC5 off | | | | deviation: the vendor powers the M.2 interface (plan 390) |
| 12-14 | DCDC2, DLDO1, DLDO2 off | | | | `[vendor: LS1]` "not use channel" |

Options:

- Protected: DCDC1, `setProtectedChannel(XPOWERS_DCDC1)` `[vendor: LS1]`.
- Charge current 500 mA, `setChargerConstantCurr(XPOWERS_AXP2101_CHG_CUR_500MA)`
  `[vendor: LS1]`. The cell is the user's 18650, so the vendor's value is kept.
  The previous image left REG 62 at its eFuse value.
- TS left at its eFuse value. LS1's `beginPower()` never writes the TS
  configuration (no `disableTSPinMeasure` anywhere in the file at that commit),
  and that is the code the board ships and charges with. R1 S11 said the vendor
  `LoRaBoards.cpp` detaches TS; at this commit it does not. The core schematic
  places a part `Rt` on the TS pin whose fitted value the PDF text does not give
  `[vendor: LS2]`, so whether a fixed resistor stands in for an NTC is
  **UNVERIFIED**; leaving TS alone matches the shipped firmware either way.
- Backup charger off, `disablePowerOutput(XPOWERS_VBACKUP)` `[vendor: LS1]`.
- GPS rail ALDO4.

Both plans call `enableBatteryMonitor()`. The vendor enables the battery voltage
measurement on both boards (`enableBattVoltageMeasure()` `[vendor: LS1]`,
`BAT_VOLTAGE` `[vendor: LG1]`); both REG 30 bit 0 and REG 18 bit 3 reset to 1
`[datasheet: DS 6.13.2.14, 6.13.2.29]`, so the write only undoes a previous
owner that cleared them.

## Deviations from the brief

- **The panel is still tried when the PMIC does not identify.** The Ultra's old
  `powerOn()` refused the panel when any rail failed. The plan now runs from the
  platform before `Display::begin()`, and a failed PMIC is logged and does not
  stop the panel, as on the T-Beam. `powerOn()` still returns false, and the
  panel stays off, when the Ultra's XL9555 panel enable does not take (two
  attempts).
- **M5.BtnPWR is no longer fed on the T-Beam.** Nothing on a LilyGO input path
  reads it; the power key reaches the UI through `Buttons`, and the long press is
  timed there. `getPWRClickCount()` still counts short presses.
- **The power key's own short and long press latches are not the gesture.** The
  UI's 800 ms hold is the long press, as on every other board; the AXP2101's
  long-press time is eFuse-set and furble does not program it.
- **`FURBLE_PANEL_128X64` stays.** It selects the SH1106 class at compile time,
  so the other two panel classes are not linked into the T-Beam image; the pins
  and the geometry it uses come from the row.

## Tests

- `i2c-adapter`: the adapter against a host double of `driver/i2c_master.h`.
  Register read and write framing, the bound on every transfer, the NACK,
  timeout and error mapping, one attempt per call, one bus per port with a
  second device joining and a stray one refused, and the AXP2101 driver on top.
- `axp-power`: the sequencer on a fake AXP2101 register file. Order, the waits
  between the right transfers, cold-boot-only steps, the probe gate that writes
  nothing, a NACK mid-plan (the failed step tried twice, recorded, and every
  later step still applied), a transient NACK absorbed, a protected-rail step
  refused, the options and their order, the REG 49 drain after the interrupt
  enable, the GPS rail read-back and the battery decode.
- `lilygo-family`, `lilygo-family-twatch-ultra`, `lilygo-family-tbeam`: every
  facts row including the T-Beam's, both rail plans stated from the vendor,
  every pin against each image's PSRAM mode, the power key decoder and the
  `Buttons` role each image's row names.
- `board-profile-lilygo-twatch-ultra`: the Ultra row's battery caps and both
  power-off columns. `board-profile-tbeam` keeps its row.
- Simulator: the Ultra's `hardware_model` row now carries the AXP2101 gauge, VBUS
  and power-off columns, and `board-row-twatch-ultra` asserts both sides.

## Verification

Run on this branch, macOS, 2026-11-29:

- Host: `ctest` 242 of 242 pass, including the five new targets.
  `tools/run_sanitized_host_tests.sh --clean` passes 238 of 238 under ASan and
  UBSan.
- Mutation check on `axp-power`: making a failed step stop the plan, and
  dropping the REG 49 drain, each fail the test (five assertions between them).
- Firmware, every env clean-built with `check_size_budget.py` and
  `stack_budget.py` passing:

  | Env | Flash | DRAM | IRAM |
  | :--- | ---: | ---: | ---: |
  | `lilygo-tbeam-supreme` | 1,904,192 / 3,145,728 | 46,772 / 48,128 | 112,640 / 113,664 |
  | `lilygo-tbeam-supreme-debug` | 2,315,776 / 3,145,728 | 51,876 / 53,248 | 132,096 / 133,120 |
  | `lilygo-twatch-ultra` | 1,918,224 / 6,291,456 | 47,188 / 49,152 | 112,384 / 115,712 |
  | `lilygo-twatch-ultra-debug` | 2,332,944 / 6,291,456 | 52,300 / 54,272 | 132,096 / 136,192 |
  | `lilygo-tdeck` | 1,920,208 / 6,291,456 | 47,472 / 49,152 | 114,944 / 115,712 |
  | `lilygo-tdeck-debug` | 2,338,336 / 6,291,456 | 52,716 / 54,272 | 135,168 / 136,192 |
  | `m5stick-s3` | 1,898,928 / 3,145,728 | 46,792 / 48,128 | 114,944 / 115,712 |
  | `m5stack-core2` | 1,946,880 / 6,291,456 | 56,080 / 57,344 | 121,036 / 121,856 |

  The T-Beam ELF carries `i2c_new_master_bus` and `i2c_acquire_bus_handle` and
  no `i2c_driver_install` or `check_i2c_driver_conflict`, so the legacy and new
  I2C drivers are never linked together.
- Simulator, the three LilyGO binaries with `SDL_VIDEODRIVER=dummy`:
  `board-row-tdeck`, `tdeck-keyboard-nav`, `tdeck-gps-sd` (with
  `FURBLE_SIM_SD=1`), `board-row-twatch-ultra`, `tbeam-supreme-l76k` and
  `tbeam-supreme-m10s` pass. They stay uncertified in the manifest, because no
  CI job builds a LilyGO simulator.
- `tools/check_doc_citations.py`: 0 errors.
- No device has run any of it.

## UNVERIFIED

1. The T-Beam core schematic part `Rt` on the TS pin: fitted or not, and its
   value. The image leaves TS at eFuse, as the factory code does.
2. The Ultra's charge termination voltage. The vendor calls
   `setChargeVoltage(4288)`, which is not one of REG 64's codes; the driver has
   no setter and the image leaves the reset value (4.2 V, revision 1.4 REG 64).
   A 4.35 V cell would then stop short of full, which is the safe side.
3. Whether a button cell is actually fitted on the Ultra. The vendor charges it,
   so the image does; a bench look confirms it.
4. The AXP2101 power-key timings (on, off and the hardware power-off hold) on
   both boards: eFuse values, not programmed here. The vendor sets a 4 s
   press-off time on both.
5. The Ultra's gauge accuracy. LilyGoLib can write a battery parameter block
   into the E-gauge (`writeGaugeData(BATTER_PARAMS)`, behind its
   `batteryCalibration` flag) `[vendor: LG1]`; furble does not, so the
   percentage is the gauge's uncalibrated estimate, and the Low battery policy
   acts on it. The voltage and the charge direction do not depend on it.
6. Every timing and every rail on a device: nothing in this plan has run on
   hardware.
7. The 0x4A identity value, still library-sourced (plan 390, C-19a).

## Not in this PR

- CST9217 touch on the Ultra and GT911 touch on the T-Deck.
- The T-Deck battery ADC on GPIO4 and the AW9364 backlight levels.
- Simulator CI lanes for the LilyGO binaries.
- The 128x64 and 410x502 layout tiers, and a three-key tier for two-control
  boards.
- New boards (T-Watch S3 Plus, T-LoRa Pager, T-Deck Pro, T-Display S3 AMOLED).
- The Ultra's GNSS rail cut on BLDO1, after the receiver's V_BCKP on VRTC
  ("LDO1(VRTC) GPS BackUp" `[vendor: LG1]`) is confirmed on a device.
- Powering the Ultra's ALDO3, ALDO4 and DLDO1 and the T-Beam's ALDO3, which only
  matters once furble drives the radio, the sensors or the NFC reader.
- Programming the AXP2101 power-key timings and the charge voltage (REG 64).
