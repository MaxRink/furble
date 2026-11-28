# 393 - M5Stack CoreS3 port

Status: port in this change. The `m5stack-cores3` environment and its `-debug`
variant build, the board row is host-tested column by column, and the simulator
models the board row. No CoreS3 has run this image and no measurement backs a
number in it. The CoreS3 SE is not part of this port.

Related: [383](383-hardware-candidates.md) (the port-cost ranking that put the
CoreS3 second), [390](390-tbeam-supreme-port.md) (the previous board port and
its shape), [386](implemented/386-board-verification.md) (how a board row is
checked against vendor documents), [336](implemented/336-gps-pin-seam.md) (the
GPS pin seam), [352](implemented/352-m5gfx-board-pin.md) (the M5GFX board pin).

## Why this board

The CoreS3 is the cheapest real port in plan 383: a finished, cased, battery
board whose every part the pinned libraries already drive. M5Unified 0.2.20 and
M5GFX 0.2.27 detect it as `board_M5StackCoreS3` and own its AXP2101 PMIC, its
AW9523B expander, the ILI9342C or ILI9342E panel, the FT6336U touch, the AW88298
speaker, the BM8563 RTC and the BMI270. The port is therefore a profile row, a
touch input arm, one environment and one sdkconfig. It adds no `lib/hal` driver
and no panel class. Plan 383 section 9 item 11 asked which bus the GPS uses;
that is settled below.

## Evidence

Sources, all retrieved 2026-11-28:

- `[CS3-PAGE]` M5Stack CoreS3 page, <https://docs.m5stack.com/en/core/CoreS3>:
  specification, pin maps, I2C address map, version change table.
- `[CS3-SCH]` M5Stack CoreS3 schematic v1.0,
  <https://m5stack-doc.oss-cn-shenzhen.aliyuncs.com/490/Sch_M5_CoreS3_v1.0.pdf>,
  7 pages, sha256 58a15454. Read from extracted text; a net next to a pin was
  matched by QFN pin number.
- `[S3-DS]` ESP32-S3 Series Datasheet v2.2, Table 2-14 Pin Mapping Between Chip
  and Flash or PSRAM, page 31.
- `[AW9523B-DS]`, `[AW88298-DS]`, `[FT6336U-DS]`, `[ILI9342E-DS]`: the part
  documents on [aw9523b.md](../docs/components/aw9523b.md),
  [aw88298.md](../docs/components/aw88298.md),
  [ft6336u.md](../docs/components/ft6336u.md) and
  [ili934x.md](../docs/components/ili934x.md).
- `[M5GFX]` and `[M5U]`: the pinned M5GFX 0.2.27 and M5Unified 0.2.20 under
  `.pio/libdeps/<env>/`. M5GFX line numbers are the patched tree furble builds
  (`patches/m5gfx_board.patch` and `m5gfx_board_noprobe.patch` applied).
- `[R5]` the researcher's fact sheet for this port. Every R5 fact used here was
  re-read in the source named beside it; R5 is not cited as evidence.

| Fact | Value | Source | State |
| :--- | :--- | :--- | :--- |
| SoC | bare ESP32-S3 QFN56 | CS3-SCH page 3, U5 | VERIFIED |
| Flash | 16 MB, GD25Q128 or W25Q128, 3.3 V | CS3-PAGE specification; CS3-SCH page 3, U6 | VERIFIED |
| PSRAM | 8 MB quad. U7 is an 8-pin ESPSRAM on SPICS1 (GPIO26) sharing SPID, SPIQ, SPIWP and SPIHD; octal mode would also claim GPIO33 to 37 (DQ4 to DQ7, DQS), which carry I2S WS and BCK and the panel SPI bus here | CS3-PAGE "8MB Quad"; CS3-SCH page 3; S3-DS Table 2-14 page 31 | VERIFIED |
| 32 kHz crystal | none; XTAL_32K_P and XTAL_32K_N carry CAM_D6 and CAM_D7 | CS3-SCH page 3 | VERIFIED |
| USB | the USB-C data pair goes to GPIO19 and GPIO20 through 22 ohm resistors, no USB-UART bridge, so the console is USB Serial/JTAG | CS3-SCH pages 2 and 3 | VERIFIED |
| Internal I2C | SDA G12, SCL G11, port 1, 400 kHz | M5GFX `src/M5GFX.cpp:501`, `:513-515`; M5U `src/M5Unified.cpp:89` | VERIFIED |
| I2C devices | AXP2101 0x34, AW9523B 0x58, FT6336U 0x38, BM8563 0x51, BMI270 0x69, BMM150 0x10, AW88298 0x36, ES7210 0x40, LTR553 0x23, GC0308 0x21 | CS3-PAGE I2C address map | VERIFIED |
| Panel | 320x240 ILI9342C, or ILI9342E from 2026.8.7, which needs M5GFX 0.2.27 or later; furble pins 0.2.27 | CS3-PAGE specification and version change table | VERIFIED |
| Panel wiring | MOSI G37, SCLK G36, CS G3, DC G35 shared with MISO and switched in `cs_control()`, reset AW9523B P1_1 | CS3-PAGE LCD pin map; M5GFX `src/M5GFX.cpp:519-528`, `:585-608`, `:1734-1740` | VERIFIED |
| Panel sleep | ILI9342E needs 120 ms in both directions between Sleep In and Sleep Out, as the ILI9342C does | ILI9342E-DS sections 5.2.12 and 5.2.13, pages 165 and 166 | VERIFIED |
| Backlight | AXP2101 DLDO1, REG 0x90 bit 7 and REG 0x99, written by M5GFX `Light_M5StackCoreS3`; no LEDC, so the LEDC APB lock trap does not apply | M5GFX `src/M5GFX.cpp:670-692` | VERIFIED |
| Touch | FT6336U 0x38, INT through AW9523B INTN on G21, x 0 to 319, y 0 to 239 | M5GFX `src/M5GFX.cpp:636-668` | VERIFIED |
| Front buttons | none in hardware. M5Unified builds BtnA, BtnB and BtnC from raw touches at y at or above 240 minus `_touch_button_height`, which is 0 until `setTouchButtonHeightByRatio()` is called | M5U `src/M5Unified.cpp:3076-3122`, `:3429-3453`; `src/M5Unified.hpp:628`, `:656` | VERIFIED |
| Power key | AXP2101 PWRON only; neither it nor the AXP2101 IRQ reaches the SoC, and touch on G21 is the only wake source | M5U `src/utility/Power_Class.cpp:350-354`; CS3-SCH page 1 | VERIFIED |
| RTC | BM8563 at 0x51; INT is net AXP_WAKEUP into AXP2101 pin 38 IRQ, a PMIC output; VDD is RTC_VDD through D8 (1N5819); BAT1 is marked NC | CS3-SCH pages 1 and 2 | VERIFIED |
| RTC_VDD source | an AXP2101 output pin, either VBackup (27) or VRTC (28); the extracted text does not separate the two | CS3-SCH page 1 | UNVERIFIED |
| Battery telemetry | level from `Axp2101.getBatteryLevel()`, voltage from the ADC, charging from `Axp2101.isCharging()`, current returns 0 on the ESP32-S3 | M5U `src/utility/Power_Class.cpp:2157-2158`, `:2077-2078`, `:2523-2524`, `:2407-2411` | VERIFIED |
| Battery | 500 mAh | CS3-PAGE description and comparison table | VERIFIED |
| Power off | `Axp2101.powerOff()` through `M5.Power.powerOff()` | M5U `src/utility/Power_Class.cpp:1296-1297`, `:1728-1733` | VERIFIED |
| External 5 V | `setExtOutput()` drives AW9523B P0_1 BUS_OUT_EN and P1_7 BOOST_EN through `_core_s3_output()`, and refuses an enable with no battery, TS above 2 V and VBUS present; `getExtOutput()` reads P0_1 back | M5U `src/utility/Power_Class.cpp:802-830`, `:885-896`, `:1021-1028` | VERIFIED |
| BUS_OUT | the switch U14 (EN = BUS_OUT_EN, active high) puts BUS_5V, the SY7088 boost output, on BUS_OUT; BUS_OUT is pin 3 of the Port A connector and pin 28 of the M-Bus | CS3-SCH pages 5 and 6 | VERIFIED |
| Port A | G1 and G2, white and yellow; nothing else on those nets | CS3-PAGE port table; CS3-SCH page 3 and page 5 J3; M5U `src/M5Unified.cpp:89` | VERIFIED |
| Port C | G18 (white, BUS_PC_RX) and G17 (yellow, BUS_PC_TX) | CS3-PAGE port table; CS3-SCH page 3; M5U `src/M5Unified.cpp:154` | VERIFIED |
| Port B and C location | whether Port B and Port C are on the CoreS3 body or on the DinBase | CS3-PAGE does not say | UNVERIFIED |
| Speaker | AW88298 at 0x36 on I2S1, BCK G34, WS G33, data G13; reset on AW9523B P0_2 | M5U `src/M5Unified.cpp:496`, `:538-567`, `:2520-2531`; AW88298-DS page 25 | VERIFIED |
| microSD | SPI on the panel bus, CS G4, CLK G36, MOSI G37, MISO G35, power ALDO4 | CS3-PAGE microSD pin map; M5U `src/M5Unified.cpp` SD pin table | VERIFIED |
| LED | the red charge LED is the AXP2101 CHGLED pin; no software LED | CS3-SCH page 1 LED1 | VERIFIED |
| IR, vibration | none on the board | CS3-PAGE lists neither | VERIFIED |
| SE detection | the CoreS3 arm probes the GC0308 at 0x21 and reports `board_M5StackCoreS3SE` when it is absent, with the M5GFX pin set or not | M5GFX `src/M5GFX.cpp:1694`, `:1751-1764` | VERIFIED |

## The board row

`{"CoreS3", {level true, voltage true, current false, charging true}, 500,
rtcBatteryBacked false, rtcOnBus true, irPin -1, MotionWake::NONE, -1,
TimedWake::NONE, powerHoldPin -1, pmicClickStreak false, sdSlot true,
canPowerOff true, powerOffPath true, modemSleep false, minBrightness 32,
sound true, light false, vibration false, ledPin -1, gpsRail true,
ledActiveLow false, irMarkLow false, GpsPinSource::BOARD_SUPPORT, -1, -1, -1}`

| Column | Value | Why |
| :--- | :--- | :--- |
| battery | level, voltage, charging; no current | the M5Unified AXP2101 paths above; current is a hard 0 on the S3 |
| capacity | 500 | CS3-PAGE |
| rtcBatteryBacked | false | BAT1 is NC and the RTC_VDD source is UNVERIFIED. The conservative answer costs bounded NVS checkpoints; the other answer could suppress them on a calendar that stopped |
| rtcOnBus | true | BM8563 at 0x51 on the internal bus, which M5Unified's PCF8563 probe reaches |
| irPin, ledPin | -1 | no emitter, no software LED |
| motion wake | NONE | the BMI270 interrupt routing is not in the pin maps read |
| timed wake | NONE | the BM8563 INT reaches only the AXP2101 IRQ output |
| powerHoldPin | -1 | the AXP2101 holds power |
| pmicClickStreak | false | the Core2 value; the power key is not a furble input |
| sdSlot | true | microSD on the panel SPI bus, which FurbleSD mounts through |
| canPowerOff, powerOffPath | true, true | battery telemetry for the policies, `Axp2101.powerOff()` for the cut |
| modemSleep | false | the light-sleep-while-connected path is StickS3 only (`FURBLE_HAS_GPS_BURST_LOCK`) |
| minBrightness | 32 | the Core2 floor. `Light_M5StackCoreS3` maps any non-zero level to DLDO1 2.5 V or more (`(b + 641) >> 5`), so the slider floor cannot render as off |
| sound, light, vibration | true, false, false | AW88298; no LED; no motor |
| gpsRail | true | `setExtOutput()` switches BUS_OUT, the Port A 5 V pin, shared with the M-Bus as on the Core2 |
| polarity columns | false, false | no driven LED or emitter pad |
| GPS pins | BOARD_SUPPORT | Port A G1/G2 from M5Unified's table, see below |
| sdCsPin | -1 | M5Unified's SD table names G4 |

`Board::clearsStaleRtcAlarm()` is true for this row, so the boot path clears a
stale BM8563 alarm flag, as on the StickC, the Core2 and the Tough.

## Decisions

- **Input.** The CoreS3 joins the Core2 arm in `UI::initInputDevices()`: the
  touch panel is an LVGL pointer, which the touch layout already makes the whole
  input, and the A, B and C callbacks stay attached and read released.
  `setTouchButtonHeightByRatio()` is not called. The panel ends at y 239, so a
  button strip would have to be a band of the visible panel, and every touch in
  it would reach LVGL as a pointer press and M5Unified as a button press at
  once. The sim-only `simButtonIndev()` arm is unchanged: the simulator reports
  its own SDL board, never the CoreS3.
- **GPS port.** Port A through `GpsPinSource::BOARD_SUPPORT`, so RX G1 and TX
  G2, the same pairing as the Core2 (pin 1, the white wire, is RX). M5Stack
  labels the Unit GPS v1.1 for Port C (G18/G17), and Port C would work
  electrically, but Port A is the one connector this port can say is on the
  unit body, its 5 V is the switched BUS_OUT and M5Unified describes it. A
  `PROFILE` row with 18/17 is the alternative if a bench run prefers Port C.
- **M5GFX pin.** `-DM5GFX_BOARD=board_t::board_M5StackCoreS3` names the board's
  own arm, the first in the ESP32-S3 section, so `check_m5gfx_pinning.py` sees
  the pinned board before any other probe and every other S3 board's probe drops
  out. The arm still runs its GC0308 probe and reports the SE, so R5 item 3 is
  settled from the source: the pin does not hide the SE.
- **SE.** Out of scope. A CoreS3 SE on this image is detected as
  `board_M5StackCoreS3SE` and gets the unknown row, which claims no battery, and
  falls to the input switch's default arm, so it has no input. Supporting it is
  a row with no battery and a second case label.
- **Console.** `FURBLE_HAS_USB_SERIAL_JTAG_CONSOLE` is 1 for
  `FURBLE_M5STACK_CORES3`, because the USB-C pair is the native USB.
- **sdkconfig.** `sdkconfig.m5stack-cores3` is `sdkconfig.m5stick-s3` with two
  changes: 16 MB flash with `partitions_two_ota_16m.csv` (the same delta
  `sdkconfig.lilygo-twatch-ultra` carries), and `CONFIG_SPIRAM_MODE_QUAD=y` in
  place of octal, from the PSRAM row above. The RTC clock stays on the internal
  RC because there is no 32 kHz crystal. The derived symbols the first build
  appended are part of the file.
- **Matrices.** The release env and its `-debug` variant join the
  `main.yml` CI list, with the 6 MB slot in the size report, so every PR builds
  both and runs the size, stack and M5GFX pin checks on them. They do not join
  `release.yml`, `pages.yml` or the web installer: an image no unit has run is
  not offered to users. They join those matrices with the first bench run.
- **Budgets.** `tools/size_budget.json` gains both envs; `tools/stack_budget.json`
  adds `m5stack-cores3` to the SD writer, MQTT, MQTT client and the three WebUI
  tasks, which this image links.

## What this change builds

- `src/FurbleBoard.cpp`: the CORES3 row and its `profileFor()` case.
- `include/FurbleBoardCaps.h`: the CoreS3 in the USB Serial/JTAG console set.
- `src/FurbleUI.cpp`: the CoreS3 in the touch input arm.
- `platformio.ini`: `m5stack-cores3` and `m5stack-cores3-debug`.
- `sdkconfig.m5stack-cores3`.
- `tools/check_m5gfx_pinning.py`, `tools/check_coupling_ratchet.py`,
  `tools/size_budget.json`, `tools/stack_budget.json`, `tools/doc_citations.json`,
  `.github/workflows/main.yml` and its test.
- `tests/host`: the `board-profile` CoreS3 row moves from the unknown row to its
  own and the SE takes the unknown row; `board-profile-cores3` compiles the same
  test under the image's macros and asserts the capability set, detection and
  the Port A pins; `platform-power-off` names the row.
- `sim/`: a `cores3` hardware profile (caps, extras, RTC fact, memory budget,
  board identity) and `sim/scenarios/e2e/board-row-cores3.txt`, certified on the
  M5StickS3 binary like the other board-row scenarios.
- Docs: README, `docs/supported-hardware.md`, the wiki copies, the board map,
  three new component pages (AW9523B, AW88298, FT6336U), the ILI934x page, the
  component index and `docs/sim.md`.

## UNVERIFIED

1. Calendar survival across a power off with the cell fitted: BAT1 is NC and the
   RTC_VDD source pin is not separated in the extracted schematic text.
2. The GPS port on hardware, Port A against Port C, and where Port B and C sit.
3. Concurrent panel and microSD traffic on the shared 3-wire bus where GPIO35 is
   both DC and MISO. It is the vendor configuration (M5GFX switches the pad in
   `cs_control()`, M5Unified's SD table names the same bus), but no furble run
   has exercised the SD writer task against LVGL flushes on it.
4. A clipped first tone: M5Unified writes the AW88298 enable sequence without
   waiting for the PLL lock or SYSST.SWS the datasheet sequence names.
5. The BMI270 interrupt routing, so no motion wake is claimed.
6. The BUS_OUT level at boot and the refusal path of `setExtOutput()` on a
   CoreS3 with no cell.
7. Whether the board holds its settings through the AW9523B and AXP2101 boot
   sequence M5GFX and M5Unified both write (`src/M5GFX.cpp:1724-1733`,
   `src/utility/Power_Class.cpp:332-348`), which overlap on REG 0x90.

## Implementation state

Implemented on branch `feat/393-cores3-port` from master `8feaf591`. Every item
in "What this change builds" is in the change. Three host stubs gained the
`board_M5StackCoreS3` value (`settings_stubs`, `time_keeper_stubs`) and the
SE value (`boundaries` and `platform` shims), because `src/FurbleBoard.cpp` now
names the CoreS3 and the profile test names the SE.

Measured sizes, macOS host, PlatformIO espressif32 6.13.0, ESP-IDF 5.5.3:

| Env | Flash | Slot | Static DRAM | IRAM | Budget recorded |
| :--- | ---: | ---: | ---: | ---: | :--- |
| `m5stack-cores3` | 1,924,992 | 6,291,456 | 46,252 | 112,640 | DRAM 47,104, IRAM 113,664 |
| `m5stack-cores3-debug` | 2,340,848 | 6,291,456 | 51,340 | 132,096 | DRAM 52,224, IRAM 133,120 |
| `m5stack-core2` (regression) | 1,946,768 | 6,291,456 | 56,096 | 121,036 | unchanged, PASS |
| `m5stick-s3` (regression) | 1,897,040 | 3,145,728 | 46,792 | 114,944 | unchanged, PASS |

Deviations from the brief:

- The sim-only `simButtonIndev()` arm in `src/FurbleUI.cpp` does not name the
  CoreS3: the simulator never reports that board, so the label would be dead.
- No `derive_sim_heap.py` row and no memory-profile scenario for `cores3`: the
  `board-row-cores3` scenario covers the row, and the memory profile gate is a
  separate pre-hardware step. `sim/memory_profile.cpp` carries a budget row so
  the `cores3` profile does not fall back to the StickS3 figures.
- `tools/check_partition_tables.py` has no CoreS3 row; it pins reference app
  sizes for the release images only.
- The UI walkthrough screenshots are not regenerated: no page, label or menu
  changed, only which input devices a new board attaches.
- Seven new lines in `src/FurbleUI.cpp` shifted 19 symbol-checked citations in
  older plans and `docs/power/ble.md`; each was moved by 7 to the line it names.

## Verification

Recorded on this branch, macOS host, no device attached:

- `FURBLE_VERSION=dev FURBLE_TEST=0 pio run -e m5stack-cores3`: SUCCESS on the
  first attempt. `-e m5stack-cores3-debug`: SUCCESS.
- `python3 tools/check_size_budget.py --env m5stack-cores3` and `-debug`: PASS
  with the figures above.
- `python3 tools/stack_budget.py --env m5stack-cores3` and `-debug`: 16 of 16
  tasks PASS on each, the SD writer, MQTT and WebUI tasks included.
- `python3 tools/check_m5gfx_pinning.py --env m5stack-cores3 --require-source`
  and the `-debug` env: PASS.
- `pio run -e m5stack-core2` and `-e m5stick-s3`: SUCCESS, both size budgets
  PASS unchanged.
- Host suite: `ctest` 239 of 239 pass, including `board-profile`,
  `board-profile-cores3` and `platform-power-off`.
- Simulator, M5StickS3 binary: `board-row-cores3` passes, and all eight
  board-row scenarios certified for that binary pass.
- `python3 tools/check_sim_scenarios.py`, `sh sim/scripts/check-doc-tokens.sh`,
  `python3 tools/check_doc_citations.py`, `python3 tools/check_coupling_ratchet.py`
  and `python3 -m unittest tests.test_check_ci_workflows tests.test_check_m5gfx_pinning
  tests.test_stack_budget tests.test_check_coupling_ratchet`: clean.
- `python3 tools/pre_review.py --base origin/master`: 14 of 14 gates.

Nothing here is a hardware result. The image has never run on a CoreS3.
