# 394 - The LilyGO family as one HAL seam

Status: implemented on `feat/394-lilygo-hal` and merged to master, then
extended by the software-safe LilyGO follow-ups on `feat/lilygo-followups` (the
last section below), not run on a device. Host tests, firmware builds and
simulator scenarios pass; every number below that a bench must confirm is listed
under UNVERIFIED.

Base. This branch is rebased onto `origin/master` at `215fb934` after the
LilyGO review fixes (#563), the HAL drivers (#560), the #531-#555 retrospective
fixes (#558) and the intervening #556, #557, #562 and #565 changes landed. Its
own commits are the shared I2C adapter and AXP2101 rail-plan sequencer, the
facts-row fold and AXP2101 backend, the plan 394 documentation, the review
fixes, and the final citation remap. The earlier `4afd1acd` merge of the two
stacked branches is no longer part of the series.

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
  driver needs no `ESP_PM_APB_FREQ_MAX` lock. It does take a power management
  lock: for the XTAL source it creates one `ESP_PM_NO_LIGHT_SLEEP` lock per
  bus (`components/esp_driver_i2c/i2c_common.c:287` and `:310`) and holds it from the
  start of each transfer to its end (`components/esp_driver_i2c/i2c_master.c:690` and `:734`, released
  on the error path too). That is acceptable against the CLAUDE.md DFS and
  light-sleep traps: the trap is an APB-clocked peripheral under DFS, which
  XTAL avoids, and the light-sleep lock is the protection the clock needs, not
  a cost to remove, because light sleep gates the source mid-transfer. The
  lock lives at most one transfer, bounded by `TIMEOUT_MS` (20 ms). The 50 Hz
  key poll is two short transfers, a few hundred microseconds a poll at
  400 kHz, so it blocks light sleep for well under 2 percent of the time; the
  measured figure is a bench item.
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
plus the options `{protectedRails, chargeCurrentMa, chargeMillivolts, ts,
backupCharge, backupMillivolts, hasGpsRail, gpsRail, panelStep}`. `ts` is
`TsPin::LEAVE`, `DETACH` (`disableTsPin()`) or `MEASURE` (`enableTsMeasure()`).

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
   the TS choice, the charge voltage target (REG 64) and then the charge
   current (REG 62) when the plan sets them, the backup charger either way, the
   power key interrupts, and one discarded `readPowerKey()`. A charge target
   that is not a REG 64 step is refused with no write and reported as options
   not applied.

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
`powerOff()` first disables the key interrupts and drains REG 49, as the
vendor does before it sleeps the PMIC (LS1 `disablePeripherals()`,
LoRaBoards.cpp lines 372 to 376, "Clear the PMU interrupt status before
sleeping"): a status bit latches only while its enable is set (DS 6.12.1), so
the release of the press that powered the board off cannot leave the next boot
a phantom edge. A refused power off re-enables the key.
The key poll feeds `LilyGo::Buttons::pmicKey()` and the click count
`getPWRClickCount()` reports.

The PMIC plan runs before `Display::begin()` on both boards, so the panel rail
is up before the panel's first command. `Plan::panelStep` names the step that
switches the panel's rail on (ALDO2, step 1, on the Ultra; ALDO1, step 5, on
the T-Beam), and `AxpPower::panelRailUp()` is true only when the PMIC
identified and that step read back. The platform records that answer with
`Display::setPanelRailReady()` and never calls `Display::begin()` when it is
false. `Display::begin()` itself refuses before `powerOn()` when the rail is
not ready, and `powerOn(false)` returns before enabling the XL9555 panel output
or driving the shared-bus selects. The UI's fallback `Display::begin()` is
compiled only for the simulator, so firmware cannot bypass the gate and enable
the panel supply into an unpowered panel. The display stays unready exactly as
when the SH1106 probe gets no answer; the rest of the image (BLE, the remote,
the battery) runs. A row with no PMIC (the T-Deck) is not gated.

### The power key as an input

`LilyGo::PmicKeySteps` turns the per-poll REG 49 latches into a level and taps.
The AXP2101 has no key level register (DS 6.13.2.1 and 6.13.2.17 carry none),
so the level is rebuilt from the latches:

- the short press latch is a completed click, which the vendor's own key loop
  treats as "pressed" (LS1 `loopPMU()`, `isPekeyShortPressIrq()`): with a
  falling edge in the same poll from rest it is a tap, and the key ends up;
- both edges with no short press latch are contact bounce around one
  transition, so the level flips: a bouncing press that ends down is held, and
  the UI still gets its 800 ms hold;
- a falling edge alone starts a hold and a rising edge alone ends it;
- the long press latch without a rising edge holds, so a hold the edges lost
  comes back once the PMIC's own long-press time passes.

The UI still times the hold itself (`LEFT_LONG_PRESS_MS`, 800 ms), as on every
other board. A release and a new press inside one 20 ms poll with no short
latch reads as a release, the one case this cannot tell apart; it is marked
`ponytail:` in the header.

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
- Charge target 4.2 V, written. The vendor calls `setChargeVoltage(4288)`
  `[vendor: LG1]`, but SensorLib v0.5.2 (`93d109d330a3b212b0a61236bbfcb1959df66f06`,
  `src/pmic/xpowers/axp2101/AXP2101Charger.cpp` `AXP2101Charger::setChargeVoltage()`),
  the library LilyGoLib pins, accepts only 5000, 4000, 4100, 4200, 4350 and
  4400 and returns false for anything else without writing, so the shipped
  firmware leaves REG 64 at its POR value, 011b = 4.2 V `[datasheet: DS
  6.13.2.62]`. The product page gives the cell as "1100mA (4.07 Wh)" (plan 387
  S11), 3.7 V nominal, a standard Li-ion cell whose full charge is 4.2 V
  `[inferred]`; no cell datasheet is published, so 4.2 V is also the
  conservative choice. REG 64 resets on a PMIC POR only, so a previous
  firmware's value survives an ESP32 reset, which is why it is written.
- TS kept and measured. The vendor enables `TS_MEASURE`, "the battery NTC
  temperature detection function" `[vendor: LG1]`, and the schematic routes an
  NTC net from the battery connector to the AXP2101 TS pin `[vendor: LG2]`, so
  a thermistor is fitted and `disableTsPin()` would remove the charger's
  temperature guard. furble calls `enableTsMeasure()`, REG 30 bit 1, because
  that bit resets on a PMIC POR only `[datasheet: DS 6.13.2.29]` and any
  XPowersLib-based firmware clears it at init (XPowersLib `initImpl()`
  `disableTSPinMeasure()`). REG 50's TS function select and current source come
  from eFuse and stay as they are, as the vendor leaves them.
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
- Charge target 4.2 V, `setChargeTargetVoltage(XPOWERS_AXP2101_CHG_VOL_4V2)`
  `[vendor: LS1, LoRaBoards.cpp line 265]`, written for the same POR reason.
- TS detached. `beginPower()` calls `PMU->init()` `[vendor: LS1, line 69]`, and
  the XPowersLib the repository pins runs `disableTSPinMeasure()` from
  `initImpl()` (`lib/XPowersLib/src/XPowersAXP2101.tpp` line 3023, "Disable NTC
  temperature detection by default") `[vendor: LS1]`. Meshtastic says the same
  for this board: "TBeam1.1 /T-Beam S3-Core has no external TS detection, it
  needs to be disabled, otherwise it will cause abnormal charging"
  (`src/Power.cpp` lines 1325 to 1327) `[library: Meshtastic]`. The first
  version of this plan read only `beginPower()` and missed the call inside
  `init()`. The vendor clears REG 30 bit 1 alone; `disableTsPin()` also sets
  REG 50 bit 4, the external fixed-input mode in which the TS voltage does not
  gate the charger, and turns the TS current source off `[datasheet: DS 6.7.4.4,
  6.13.2.46]`. That is the stronger form of the same decision: the datasheet
  protects the battery temperature only with REG 50 bit 4 at 0.
- Backup charger off, `disablePowerOutput(XPOWERS_VBACKUP)` `[vendor: LS1]`.
- GPS rail ALDO4.

Both plans call `enableBatteryMonitor()`. The vendor enables the battery voltage
measurement on both boards (`enableBattVoltageMeasure()` `[vendor: LS1]`,
`BAT_VOLTAGE` `[vendor: LG1]`); both REG 30 bit 0 and REG 18 bit 3 reset to 1
`[datasheet: DS 6.13.2.14, 6.13.2.29]`, so the write only undoes a previous
owner that cleared them.

## Deviations from the brief

- **The panel is gated on its rail, not on the whole plan.** The Ultra's old
  `powerOn()` refused the panel when any rail failed; now only the panel step
  counts (`panelRailUp()`), on the T-Beam too, which used to try the OLED with
  no PMIC. `Display::setPanelRailReady()` and `Display::begin()` hold that gate,
  the UI fallback is simulator-only, and `powerOn(false)` refuses before any
  side effect, so a failed rail never enables the Ultra's XL9555 panel output.
  `powerOn(true)` still returns false, and the panel stays off, when that
  expander enable does not take (two attempts).
- **M5.BtnPWR is no longer fed on the T-Beam.** Nothing on a LilyGO input path
  reads it; the power key reaches the UI through `Buttons`, and the long press is
  timed there. `getPWRClickCount()` still counts short presses.
- **The power key's own short and long press latches help, but are not the
  gesture.** They rebuild the level the edges cannot carry alone; the UI's
  800 ms hold is still the long press, as on every other board, and the
  AXP2101's long-press time is eFuse-set and furble does not program it.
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
  refused, the options and their order (REG 64 before REG 62, TS detach,
  TS measure, an off-step charge target refused), the REG 49 drain after the
  interrupt enable, `panelRailUp()` for a panel step that read back, one that
  did not, an unidentified PMIC and a plan with no panel step, the GPS rail
  read-back and the battery decode.
- `hal-drivers`: `setChargeVoltage()` for every REG 64 step with bits 7:3 kept,
  5.0 V and off-step targets refused with no write, and `enableTsMeasure()`
  touching REG 30 alone.
- `lilygo-family`, `lilygo-family-twatch-ultra`, `lilygo-family-tbeam`: every
  facts row including the T-Beam's, both rail plans stated from the vendor,
  every pin against each image's PSRAM mode, the TS mode, charge target and
  panel step of both plans, the power key decoder (a click in one poll, a
  bouncing press that ends held, a bouncing release, the long press latch, a
  late short latch) and the `Buttons` role each image's row names.
- `lilygo-power`: the production LilyGO device I/O on the T-Watch Ultra
  against a host I2C double. `powerOn(false)` returns false with no bus opened,
  no I2C transfer and no GPIO driven, so the XL9555 panel output is never
  enabled on a failed rail; `powerOn(true)` writes the XL9555 output and
  direction registers for pin 7 and drives the shared-bus selects high.
  `display-probe` also pins the `Display::Detail::panelStartAllowed()` gate.
- `board-profile-lilygo-twatch-ultra`: the Ultra row's battery caps and both
  power-off columns. `board-profile-tbeam` keeps its row.
- Simulator: the Ultra's `hardware_model` row now carries the AXP2101 gauge, VBUS
  and power-off columns, and `board-row-twatch-ultra` asserts both sides.

## Verification

Run on this branch, macOS, 2026-12-23, after the review fixes and the rebase
onto `215fb934`:

- Host: `ctest` 248 of 248 pass, including the new `lilygo-power` target;
  `hal-drivers` is 444 checks. `python3 -m unittest
  tests.test_sim_profile_sdkconfig tests.test_stack_budget` passes 37 of 37.
  The sanitized host suite was not rerun in this pass.
- Mutation checks: making a failed step stop the plan, and dropping the REG 49
  drain, fail `axp-power` (five assertions between them); reading a bounced
  press as a tap again fails five `lilygo-family` assertions; a panel gate
  that ignores the failed step fails `axp-power`; enabling the XL9555 or any
  other side effect on a failed rail fails `lilygo-power`.
- Firmware, the three release envs rebuilt with `check_size_budget.py` and
  `stack_budget.py` passing:

  | Env | Flash | DRAM | IRAM |
  | :--- | ---: | ---: | ---: |
  | `lilygo-tbeam-supreme` | 1,920,368 / 3,145,728 | 46,868 / 48,128 | 112,640 / 113,664 |
  | `lilygo-twatch-ultra` | 1,934,368 / 6,291,456 | 47,292 / 49,152 | 112,640 / 115,712 |
  | `m5stick-c` | 1,545,248 / 1,740,800 | 55,420 / 56,320 | 114,024 / 114,688 |

  `derive_sim_heap.py --env lilygo-tbeam-supreme` gives static DRAM 46872 and
  derived free 195400, synced into `sim/coverage/board_heap.json` and
  `sim/coverage/memory_budget.json`. The debug and T-Deck envs were not rebuilt
  in this pass.

  No LilyGO ELF carries `i2c_driver_install` or `check_i2c_driver_conflict`,
  so the legacy and new I2C drivers are never linked together.
- Simulator, the three LilyGO binaries with `SDL_VIDEODRIVER=dummy`:
  `board-row-tdeck`, `tdeck-keyboard-nav`, `tdeck-gps-sd` (with
  `FURBLE_SIM_SD=1`, its declared capability), `board-row-twatch-ultra`,
  `tbeam-supreme-l76k` and `tbeam-supreme-m10s` passed on the earlier branch
  run. The follow-up added the CI lanes, rebuilt them and certified the four
  T-Deck/Ultra scenarios (see "Follow-up" below); they are no longer uncertified
  for lack of a LilyGO simulator job.
- `tools/check_datasheet_citations.py` and `tools/check_doc_citations.py`: 0
  errors. `tools/pre_review.py --base origin/master`: 14 gates pass.
- No device has run any of it.

## UNVERIFIED

1. The T-Beam core schematic part `Rt` on the TS pin: fitted or not, and its
   value. The image detaches TS, as the vendor's init and Meshtastic do, so a
   fixed resistor there no longer matters to the charger.
2. The Ultra cell's chemistry. No cell datasheet is published; 3.7 V nominal
   from the product page's 1100 mAh and 4.07 Wh points to a 4.2 V Li-ion cell,
   and 4.2 V is what the shipped firmware charges to, because its 4288 mV call
   writes nothing. If the cell were a 4.35 V part it would stop short of full,
   which is the safe side.
3. Whether a button cell is actually fitted on the Ultra. The vendor charges it,
   so the image does; a bench look confirms it.
4. The AXP2101 power-key timings (on, off and the hardware power-off hold) on
   both boards: eFuse values, not programmed here. The vendor sets a 4 s
   press-off time on both. The exact missing register fields are row C-19f in
   [../docs/components/axp2101.md](../docs/components/axp2101.md); no guessed
   setter is shipped.
5. The Ultra's gauge accuracy. LilyGoLib can write a battery parameter block
   into the E-gauge (`writeGaugeData(BATTER_PARAMS)`, behind its
   `batteryCalibration` flag) `[vendor: LG1]`; furble does not, so the
   percentage is the gauge's uncalibrated estimate, and the Low battery policy
   acts on it. The voltage and the charge direction do not depend on it. The
   missing parameter register map and byte layout are row C-19g in
   [../docs/components/axp2101.md](../docs/components/axp2101.md); no guessed
   calibration writer is shipped.
6. Every timing and every rail on a device: nothing in this plan has run on
   hardware.
7. The 0x4A identity value, still library-sourced (plan 390, C-19a).
8. The T-Deck's 2:1 GPIO4 divider ratio: the vendor example's
   `readAdcVoltage() * 2` only, not a schematic or measured value. The pin and
   the ADC13 channel are vendor facts; the multiplier is UNVERIFIED until a
   bench meter reading (section "Follow-up" below).
9. The whole Goodix GT911 touch protocol: every register, address, timing and
   frame byte comes from the pinned M5GFX 0.2.36 `Touch_GT911.inl`; no Goodix
   datasheet was opened. The touch reset and interrupt pins for the T-Deck Plus
   are not stated anywhere in this tree. No board wires the driver.
10. The CST9217 register protocol stays vendor-code-derived from SensorLib at
   93d109d3; its new production Port adapter is host-tested but no board wires
   it, and the T-Watch Ultra touch path stays bench-gated.

## Not in this PR (follow-up status)

The plan 394 branch left these out. Status after `feat/lilygo-followups`:

- CST9217 touch on the Ultra and GT911 touch on the T-Deck: **pure driver
  groundwork added, no board path.** `lib/hal/CST9217` and its new
  `src/FurbleCst9217Port.cpp` adapter are host-tested, and `lib/hal/GT911.{h,cpp}`
  is a pure, host-tested vendor-code-derived driver with a full citation-gap
  table. No board wires either touch controller; reset/int pins and bus capture
  are still bench-blocked.
- The T-Deck battery ADC on GPIO4: **implemented voltage only** through the
  ESP-IDF ADC oneshot driver and curve-fitting calibration; the 2:1 ratio stays
  bench-UNVERIFIED, no level/current/charging is invented, and Low battery/Auto
  off stay off. The AW9364 backlight levels remain open.
- Simulator CI lanes for the LilyGO binaries: **implemented**. `.github/workflows/sim-e2e.yml`
  builds T-Deck, T-Watch Ultra and T-Beam Supreme in separate build directories,
  runs the certified scenarios, and the four T-Deck/Ultra scenarios are
  `certified: true` in `sim/scenarios/manifest.json`.
- The 128x64 and 410x502 layout tiers, and a three-key tier for two-control
  boards: the **draw-buffer clamp** is raised to 410x502 (visible in
  `include/FurbleUIMemory.h`), so the full panel gets 27,060-byte bands; the
  layout tiers themselves stay open.
- New boards (T-Watch S3 Plus, T-LoRa Pager, T-Deck Pro, T-Display S3 AMOLED):
  open.
- The Ultra's GNSS rail cut on BLDO1, after the receiver's V_BCKP on VRTC
  ("LDO1(VRTC) GPS BackUp" `[vendor: LG1]`) is confirmed on a device: open and
  bench-blocked.
- Powering the Ultra's ALDO3, ALDO4 and DLDO1 and the T-Beam's ALDO3, which only
  matters once furble drives the radio, the sensors or the NFC reader: open.
- Programming the AXP2101 power-key timings: **still not implemented**, because
  no read datasheet revision gives the registers; documented as C-19f in
  `docs/components/axp2101.md` and left at the eFuse default.
- The rest of the stale `src/FurblePlatform.cpp` line citations. About 100
  documents cite lines that were already wrong on master before this branch;
  the remap tool moves them with this diff but cannot make them right. Only the
  `docs/components/m5pm1.md` rows the review named (1, 3 and 12) are pointed at
  their code here; the rest belong to the separate master citation resync.

## Review record

An independent review of `4afd1acd..87eb9835` confirmed both rail plans, the
500 mA codes, the Ultra TS decision, the threading and the bus ownership, and
found no blocker. Its findings, each checked against the cited source and
fixed on this branch:

| Id | Finding | Resolution |
| :--- | :--- | :--- |
| S1 | The vendor does detach TS on the T-Beam: `PMU->init()` runs XPowersLib `initImpl()` `disableTSPinMeasure()`, and Meshtastic records abnormal charging otherwise | Fixed. `TBEAM_PLAN.ts` is `TsPin::DETACH`; the plan comment, this plan and the plan 390 follow-up are corrected. Verified in the review's copies of `XPowersAXP2101.tpp` line 3023 and Meshtastic `Power.cpp` lines 1325 to 1327, and in LS1 `LoRaBoards.cpp` line 69 |
| S2 | Nothing read `failedSteps`, though the header said the Ultra keeps its panel dark | Fixed. `Plan::panelStep` and `panelRailUp()` gate `Display::begin()`; the platform records the answer with `Display::setPanelRailReady()`, `Display::begin()` refuses before `powerOn()` when the rail is down, the UI fallback is simulator-only, and `LilyGo::powerOn(false)` returns before the XL9555 panel enable or any select. `axp-power`, `lilygo-family`, `lilygo-power` and `display-probe` pin it |
| S3 | REG 64 resets on a PMIC POR only, so a previous firmware's charge target survives | Fixed. `AXP2101::setChargeVoltage()` (REG 64, DS 6.13.2.62) with `hal-drivers` cases and `Plan::chargeMillivolts`; 4.2 V on both boards. The Ultra's vendor value 4288 is not a step and SensorLib writes nothing for it, so 4.2 V is both the shipped and the cell-safe value. The Ultra's TS measurement is set explicitly by `enableTsMeasure()`. UNVERIFIED 2 is restated |
| N1 | The adapter claimed it takes no power management lock | Fixed in `include/FurbleI2c.h` and above: the driver holds `ESP_PM_NO_LIGHT_SLEEP` per transfer, which is what an XTAL-clocked transfer needs and does not touch the DFS trap |
| N2 | Both edges in one poll read as a tap with the level released, so a bouncing press lost its hold | Fixed. The short and long press latches rebuild the level, with five new decoder cases |
| N3 | The remap shifted many `src/FurblePlatform.cpp` citations that were already stale | The `docs/components/m5pm1.md` rows 1, 3 and 12 point at `updatePowerConfig()`, `m5pm1Access()` and `unlockDownloadRecovery()`; the rest are left for the master resync, listed under Not in this PR |
| N4 | `powerOff()` did not drain REG 49 or disable the key interrupt before the cut | Fixed, citing LS1 `disablePeripherals()` |

## Follow-up: software-safe LilyGO items (`feat/lilygo-followups`, 2026-12-23)

State: implemented on `feat/lilygo-followups` against `origin/master` `20b14a5c`,
not run on a device. Every item is host-tested, built and/or run in the
simulator; physical facts remain under UNVERIFIED and "Not in this PR" above.

- **Simulator CI lanes.** `.github/workflows/sim-e2e.yml` builds the T-Deck,
  T-Watch Ultra and T-Beam Supreme simulator binaries in separate
  `sim/build-tdeck`, `sim/build-twatch-ultra` and `sim/build-tbeam-supreme`
  directories with `FURBLE_SIM_M5GFX_BOARD=board_M5StampS3`, then runs
  `sim/scripts/run-e2e.sh` for all three board ids. The four scenarios waiting
  for a lane (`board-row-tdeck`, `board-row-twatch-ultra`,
  `tdeck-keyboard-nav`, `tdeck-gps-sd`) are certified in
  `sim/scenarios/manifest.json`; `tests/test_sim_ci_contract.py` pins the lanes
  and `docs/sim.md` documents the T-Beam profile row.
- **N8 console UART.** All three `sdkconfig.lilygo-*` select USB Serial/JTAG as
  the primary console (`CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG=y`,
  `CONFIG_ESP_CONSOLE_SECONDARY_NONE=y`, no UART console, `UART_NUM=-1` and
  `ROM_SERIAL_PORT_NUM=4`), leaving UART0/GPIO43/44 free for GNSS on the T-Deck
  Plus and T-Watch Ultra. `src/FurbleConsole.cpp`, `docs/components/board-map.md`
  and `docs/console-commands.md` match, and `tests/test_lilygo_console_config.py`
  pins every LilyGO sdkconfig.
- **N10 draw-buffer clamp.** `include/FurbleUIMemory.h` raises
  `MAX_WIDTH`/`MAX_HEIGHT` to 410x502, so the Ultra's panel gets 410 x 33 x 2 =
  27,060-byte bands (54,120 bytes for two internal DMA buffers) instead of being
  clamped to 320x240. `tests/host/ui_memory_test.cpp`, `sim/memory_profile.cpp`,
  `tools/derive_sim_heap.py`, `tests/test_sim_profile_sdkconfig.py` and the
  board map are updated.
- **N7 input state across begin retries.** `Buttons::begin()` configures pins
  and resets once (`m_Configured`), so later retries while the keyboard is
  probed do not clear queued keys, trackball steps, held roles or the PMIC key
  level. A public `reset()` is the test seam; `lilygo_family_test.cpp` and
  `lilygo_power_test.cpp` pin retry preservation.
- **T-Deck voltage-only battery ADC.** `include/FurbleBatteryAdc.h` holds the
  pure 2:1 decode, and `src/FurblePlatform.cpp` reads GPIO4 through the ESP-IDF
  ADC oneshot driver and curve-fitting calibration behind `FURBLE_BATTERY_ADC`
  (`FURBLE_BATTERY_ADC=1` in the build profile, `esp_adc` dependency only for
  that profile). The T-Deck row claims voltage only; no percentage curve,
  current or charging bit is invented, so Low battery and Auto off stay off. The
  simulator gauge is `voltage_only`. The 2:1 ratio is still the vendor example's
  and bench-UNVERIFIED (UNVERIFIED 8).
- **Raw I2C and touch groundwork.** `I2c::Device::transmit()` and
  `writeRead()` send bounded raw packets through `i2c_master_transmit` and
  `i2c_master_transmit_receive` (`tests/host/i2c_adapter_test.cpp`).
  `src/FurbleCst9217Port.{h,cpp}` adapts the shared adapter plus an active-low
  reset GPIO to `HAL::CST9217::Port` (`tests/host/cst9217_port_test.cpp`).
  `lib/hal/GT911.{h,cpp}` is a pure vendor-code-derived Goodix GT911 driver
  with host cases in `hal_drivers_test.cpp` and the full gap table in
  `docs/components/gt911.md`; `lib/hal/CLAUDE.md` conventions and
  `tools/portable_core_manifest.txt` include it. No board instantiates either
  touch driver or the CST9217 adapter; touch wiring and both protocol claims
  remain bench-blocked (UNVERIFIED 9 and 10).
- **AXP2101 power-key timings and E-gauge calibration.** Not invented: neither
  AXP2101 datasheet revision read in this tree gives the timing registers or the
  calibration parameter map/layout. `docs/components/axp2101.md` records the
  exact gaps as C-19f and C-19g and explains why the eFuse timing and
  uncalibrated gauge estimate are left untouched; no Plan field or setter is
  added.
- **Docs and stale plan cleanup.** `docs/components/board-verification.md`
  records the three implemented LilyGO rows (T-Deck/T-Deck Plus, T-Watch Ultra
  and T-Beam Supreme) and the remaining unported candidates instead of claiming
  no profile or environment exists; README, supported-hardware, wiki and
  CST9217 wording now say the touch driver is bench-gated groundwork with no
  board path. Line citations were remapped after the source changes.

Verification on this branch, macOS, 2026-12-23, no device attached (this table
supersedes the earlier pre-merge T-Beam/Ultra figures above):

- Host `ctest`: 250 tests ran, 249 passed. The one failure was the pre-existing
  load-dependent `control-tsan-wrapper-contract` CTest timeout (10 s limit)
  during the full parallel-with-builds run; re-run alone afterwards it passes
  (`100% tests passed`, 3.70 s), and `sh tests/host/run_tsan_race_contract.sh`
  prints `run_tsan_race wrapper contract: PASS`. New/affected targets include
  `i2c-adapter`, `cst9217-port`, `hal-drivers` (663 checks), `battery-adc`,
  `lilygo-family`, `lilygo-power`, `axp-power` and
  `board-profile-lilygo-*`. `python3 -m unittest tests.test_sim_ci_contract
  tests.test_lilygo_console_config tests.test_sim_profile_sdkconfig
  tests.test_portability_inventory tests.test_check_datasheet_citations` passes
  53 of 53.
- Firmware builds (`FURBLE_VERSION=dev FURBLE_TEST=0`), `check_size_budget.py`
  and `stack_budget.py` all PASS (16 tasks each on the three LilyGO images, 11
  on `m5stick-c`):

  | Env | Flash / slot | DRAM / budget | IRAM / budget |
  | :--- | ---: | ---: | ---: |
  | `lilygo-tdeck` | 1,931,568 / 6,291,456 | 47,456 / 49,152 | 114,944 / 115,712 |
  | `lilygo-tbeam-supreme` | 1,914,928 / 3,145,728 | 46,724 / 48,128 | 112,384 / 113,664 |
  | `lilygo-twatch-ultra` | 1,928,944 / 6,291,456 | 47,148 / 49,152 | 112,384 / 115,712 |
  | `m5stick-c` | 1,545,248 / 1,740,800 | 55,420 / 56,320 | 114,024 / 114,688 |

  `derive_sim_heap.py --env lilygo-tbeam-supreme` gives static DRAM 46,728 and
  derived free 195,800, synced into `sim/coverage/board_heap.json` and
  `sim/coverage/memory_budget.json`. `tests/test_sim_profile_sdkconfig.py`
  passes after the sync.
- Simulator binaries rebuilt with `sim/build.sh` and run with
  `SDL_VIDEODRIVER=dummy`: T-Deck (`sim/build-tdeck`) passed
  `board-row-tdeck`, `tdeck-gps-sd` and `tdeck-keyboard-nav` (3 of 3);
  T-Watch Ultra (`sim/build-twatch-ultra`) passed `board-row-twatch-ultra`
  (1 of 1); T-Beam Supreme (`sim/build-tbeam-supreme`) passed
  `tbeam-supreme-l76k` and `tbeam-supreme-m10s` (2 of 2).
- Gates: `check_sim_scenarios.py`, `check_sim_coverage.py`,
  `check_sim_heap_escape.py`, `check_portability_inventory.py --check`,
  `check_datasheet_citations.py` (0 errors, 66 cited, 32 page gaps of 98),
  `check_doc_citations.py` (0 errors) and `tools/pre_review.py --base
  origin/master` (14 gates) pass.
- No device has run any of this.
