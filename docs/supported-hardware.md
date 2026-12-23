# furble supported hardware

This is the reference for the controllers, cameras, and GPS units furble
supports. It is taken from the firmware source and the build configuration, so
it matches the shipped behaviour. For a friendly overview see the top level
[README](../README.md).

## Controllers and build environments

furble defines ten firmware environments, one per board family. Seven are M5
images: six in the release matrix and the bench-only `m5stack-cores3`, which CI
builds but release, Pages and the web installer omit until a unit has run.
M5Unified detects the exact M5 board at runtime, so one M5 image covers a board
family, and an image that runs on exactly one board pins it at build time
instead, which skips detection and drops the other boards' probes and display
drivers. The other three are LilyGO boards, which M5Unified
cannot detect at all, so each image answers with its compile-time row and wires
its panel, input devices and rails itself, all three from their facts row in
`include/FurbleLilyGo.h`: the buses, the panel, the inputs and, on the T-Watch
Ultra and the T-Beam Supreme, the AXP2101 rail plan the `lib/hal` driver runs
over the shared I2C adapter (plan 394). **None of the three is in the release, Pages or
web-installer matrix, and none has run on a device.** CI (`main.yml`) builds
`lilygo-tdeck` and `lilygo-twatch-ultra` with their `-debug` profiles and checks
both against `tools/size_budget.json` and `tools/stack_budget.json`; the
reproducible build workflow builds `lilygo-tbeam-supreme` and its `-debug`
profile against the same budgets. Every environment has a matching `-debug`
variant that adds verbose logging and the USB serial console.

| Build env | Chip | Flash | MQTT | Boards it runs on | Touch | Notes |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `m5stick-c` | ESP32 | 4 MB | No | M5StickC | No | End of life. |
| `m5stick-c-plus` | ESP32 | 4 MB | No | M5StickC Plus, M5StickC Plus2 (EOL) | No | Plus and Plus2 share the image. The Plus2 is end of life. |
| `m5stick-s3` | ESP32-S3 | 8 MB | Yes | M5StickS3 | No | Native USB Serial/JTAG. PSRAM enabled. Only board with Sleep while connected and Watchdog. |
| `m5stack-core` | ESP32 | 4 MB | No | M5Stack Core (Basic/Gray) | No | No Auto off or Low battery. No IR emitter, no RTC, no software power off. |
| `m5stack-core2` | ESP32 | 16 MB | Yes | M5Stack Core2, M5Tough (untested) | Yes | PSRAM enabled. On-screen shutter buttons, touch calibration, power-button screen lock. The firmware detects the M5Tough and branches for it, but it has not been verified on hardware. The Tough shares the Core2 SD slot, speaker and BM8563; no backup cell is recorded for its RTC. |
| `m5stack-cores3` | ESP32-S3 | 16 MB | Yes | M5Stack CoreS3; the CoreS3 SE untested | Yes | Bench port with no device run yet; CI builds it, release and the web installer do not. Touch calibration, power-button screen lock. 8 MB quad PSRAM, native USB Serial/JTAG console, AXP2101 battery level, voltage and charge state (no current), 320x240 ILI9342C or ILI9342E with FT6336U touch, AW88298 speaker, microSD on the panel bus, BM8563 RTC with no timed wake and no backup cell. No front buttons, IR, LED or vibration motor. GPS on Grove Port A, G1/G2. |
| `waveshare-s3-eth` | ESP32-S3 | 16 MB | Yes | Waveshare ESP32-S3-ETH | No | Display-less wired-Ethernet node pinned to the display-less StampS3, so no M5 probe touches the W5500 pins. Wi-Fi and BLE 5 on the SoC, W5500 for wired Ethernet. No PMIC, battery, RTC part, IMU or IR, and no software power-off path. Hardware verification remains outstanding. |
| `lilygo-tdeck` | ESP32-S3 | 16 MB | Yes | LilyGO T-Deck and T-Deck Plus | No | A 2.8 inch 320x240 ST7789, an ESP32-C3 keyboard over I2C (polled, because its firmware drives no interrupt line), a Hall-sensor trackball whose roll steps the focus, a MAX98357A speaker and a microSD slot on the panel's SPI bus (CS 39). No PMIC and no gauge: battery voltage only from the GPIO4 2:1 divider (ratio from the vendor example, bench UNVERIFIED); no level, current or charge state is claimed, so Low battery and Auto off stay off. No software power-off, no IR, no IMU, no RTC part. GPS pins are the Grove UART the T-Deck Plus puts its MIA-M10Q on. |
| `lilygo-twatch-ultra` | ESP32-S3 | 16 MB | Yes | LilyGO T-Watch Ultra | No | A 2.06 inch CO5300 AMOLED over quad SPI, drawn in portrait at its native 410x502 because the controller cannot exchange rows and columns, 8 MB quad PSRAM, an AXP2101 that reports battery level, voltage and charging state and cuts power in software, so Auto off and Low battery are offered, an MIA-M10Q GNSS, a MAX98357A speaker and a microSD slot on its own SPI bus (SCK 35, MISO 33, MOSI 34, CS 21). **Input is two keys**: BOOT selects, a click of the power key moves the focus (it wraps, so every row is reachable) and holding the power key for 0.8 s goes back. The CST9217 touch controller is not wired into the image: its vendor-code-derived driver and I2C port adapter are host-tested groundwork only and bench-gated. The BHI260AP and the DRV2605 have no backend. |
| `lilygo-tbeam-supreme` | ESP32-S3 | 8 MB | Yes | LilyGO T-Beam Supreme, L76K or MAX-M10S trim | No | Bench port with no device run yet. 8 MB quad PSRAM, 8 MB flash, AXP2101 battery level, voltage and charge direction, 128x64 1-bit SH1106 OLED, GPS on UART RX 9 / TX 8, 32.768 kHz crystal on XTAL_32K, microSD on its own SPI bus (SCK 36, MISO 37, MOSI 35, CS 47). No touch, IR, LED, speaker or vibration motor. |

The LilyGO T-Beam Supreme is the first non-M5 board. M5Unified cannot detect
it, so the image pins M5GFX at the display-less StampS3 family only to take the
no-probe return, and `Board::compiledProfile()` answers with the T-Beam row
rather than with whatever M5Unified reports. Its facts row names the AXP2101 on
the board's own I2C bus 1 (SDA 42, SCL 41), which the `lib/hal` register driver
reaches through the shared I2C adapter, and the rail plan it runs: the vendor's
order with the SX1262 and the M.2 rails left off, a 500 mA charge current to
4.2 V, the TS pin detached from the charger because the board has no battery
thermistor (the vendor's PMIC library and Meshtastic both disable it, and
Meshtastic records abnormal charging otherwise), and the power-key latch
cleared at boot and before every power off, so a press before the boot is not
a click. The panel is started only when its ALDO1 rail reads back on. The OLED runs
through M5GFX's `Panel_SH110x` on bus 0 (SDA 17, SCL 18) with its address
probed at 0x3C and then 0x3D, and is drawn at its real 128x64 geometry with
the compact 10 px menu icons and 10 px metric font. BOOT is the left role and a
press of the power key selects;
there is no third key, so the focus moves one way and wraps. ALDO4 is the
receiver's supply and the only rail furble switches; ALDO1 (OLED, BME280,
magnetometer and their I2C pull-ups) is never cut. No enable pin is driven, because GPIO7 is the L76K's
WAKE_UP while pin 5 of the MAX-M10S is EXTINT, and an image cannot tell the
trims apart. The microSD slot is on its own SPI bus, which the SD service
brings up from the row's wiring on SPI2_HOST; the card is on BLDO1. The
SX1262 radio is left unpowered rather than slept, the QMI8658 IMU has no
backend, the RTC part is not read because the vendor wiki and the schematic
disagree on it (PCF85063ATL against PCF8563), and the row keeps the
conservative RTC-backing and GPS-backup answers. Every one of those is a bench
item in [plan 390](../plans/390-tbeam-supreme-port.md), not a measured result.

The M5Stack CoreS3 is a detected M5 board: M5Unified 0.2.20 and M5GFX 0.2.27
drive its AXP2101, its AW9523B expander, the panel, the touch controller, the
speaker and the RTC, so the port is a profile row, the touch input arm and an
environment, with no new driver. The board has no front buttons. Its touch panel
ends at row 239, so M5Unified's virtual A, B and C buttons below row 240 never
fire, and the on-screen touch layout is the whole input, as on the Core2's
screen. The power key is the AXP2101 PWRON input: M5Unified reads its press
latch as `M5.BtnPWR`, and a double click toggles the screen lock, as on the
Core2. Holding it powers the board off in the PMIC. The BM8563 alarm drives the
AXP2101 IRQ pin, which reaches no SoC pin; the PMIC can power on from that pin
only by a factory customization nobody has confirmed for this part, so there is
no timed wake, and the RTC backup cell footprint is not fitted, so the calendar
is not treated as battery backed. Port A is G1/G2 with nothing else on it and
nothing drives it at boot, and its 5 V pin is the boost output that
`M5.Power.setExtOutput()` switches for Port A and the M-Bus together. M5Stack
labels the Unit GPS v1.1 for Port C (G18 RX, G17 TX); this image reads the GPS
on Port A, the one Grove connector on the CoreS3 board itself (the schematic
brings Port B and Port C out only on the M-Bus header).
The CoreS3 SE is detected as a different board. It takes the same touch input
and the unknown row, which claims no battery, SD card, speaker or RTC, so it is
operable but untested.
Every one of those is recorded with its source in
[plan 393](../plans/393-cores3-port.md); none is a measured result.

The LilyGO T-Watch Ultra runs the same AXP2101 backend from its own row: ALDO1
(microSD), ALDO2 (panel), BLDO1 (GNSS) and BLDO2 (speaker) at 3.3 V in the
vendor's order, the unused DCDC2 to DCDC5 and CPUSLDO off, a 500 mA charge
current to 4.2 V for its 3.7 V nominal 1100 mAh cell, the TS pin kept on the
cell's thermistor with its measurement enabled, the panel started only when its
ALDO2 rail reads back on, and the
RTC button cell charged at 3.3 V, as LilyGoLib does. The battery level is the
AXP2101 E-gauge, so it reads only with a cell fitted and the gauge on. Its
gestures:

| Key | Gesture | Action |
| :--- | :--- | :--- |
| BOOT (side) | press | select the focused row |
| Power key | click | move the focus to the previous row, wrapping at the top |
| Power key | hold 0.8 s | back, the long press every board has on its left role |

Holding the power key for the PMIC's own power-off time (an eFuse value furble
does not program) still cuts power in hardware. The GNSS rail is not cut on this
board yet. Every value is cited in [plan 394](../plans/394-lilygo-hal.md); none
has run on a device.

The Waveshare ESP32-S3-ETH is a mains or PoE node rather than a handheld. Its
board row reports no battery and no PMIC, so `status` shows battery level and
voltage as unknown and never infers USB or PoE power. It reports no software
power-off path: there is no PMIC, no battery and no switchable rail, so
`Platform::powerOff()` logs a refusal and returns failure instead of falling
through to a deep sleep start, which arms no wake source on this board and
would leave the node asleep until a power cycle rather than remove power. The
board has no RTC part, no IR emitter and no IMU. A microSD slot is wired to
GPIO 4 to 7, but no card-select pin is mapped, so the profile reports no SD
slot while the image still compiles the SD stack. Wi-Fi and BLE 5 are
available on the SoC alongside the wired link. PoE is an optional module that
feeds POE_5V, the same net as VBUS, so firmware cannot claim either source.

Flash figures are the build configuration, not the current retail part. The
`m5stack-core` environments are built for 4 MB (`CONFIG_ESPTOOLPY_FLASHSIZE_4MB`
and `partitions_two_ota_large.csv`), while current Core Basic units ship 16 MB;
the simulator carries both as `core-4mb` and `core-16mb` so a scenario states
which one it models. The Core family has no IR emitter and the Core has no RTC
chip; the IP5306 reports a charge-state bit but no voltage or current.

The opt-in HTTPS WebUI is compiled for the four 8 MB/16 MB profiles. The
M5StickS3 is **not yet a supported WebUI target**. With WiFi connected, the
companion service and the display running, it measured 13,543 free / 12,788
largest internal bytes with the WebUI off before plan 305, and 10,607 / 9,716
with the 3 KiB supervisor, which is below the 20,480 / 12,288-byte server
floor. Plan 305 then measured 27,351 free / 25,588 largest with the WebUI off,
above the floor on paper but without a server start. The 8 KiB main-stack
experiment measured 30,007 free / 28,660 largest with MQTT off. Plan 311
restored the 12 KiB main stack, which leaves an inferred 25,911 free, and #407
moved the MQTT event queue to PSRAM. The largest block, a real TLS handshake, a
settings write and a soak are still unmeasured. The runtime gate keeps a
low-memory image closed with a measured log line instead of boot-looping. The
Core2, `esp32-s3-headless` and Waveshare profiles have more headroom but their
WebUI budgets are inferred, not measured. See
[WebUI and REST API](webui.md#memory-budget).

The developer-only `esp32-s3-headless` profile uses the documented 8 MB
ESP32-S3-DevKitC-1 board and also includes MQTT. The 4 MB profiles omit the
MQTT implementation, component dependencies, settings, and console capability.
For an oversized Core debug image, `m5stack-core-usb-debug` is a separate
USB-UART-only fallback with one factory app partition. It is not a supported
release environment, does not provide wireless updates or rollback, and is not
included in the web installer. Normal CI builds two mandatory Core debug
profiles: this one and the dual-OTA `m5stack-core-debug`, which fits its OTA
slot again after the plan 314 flash slimming. It keeps the full
`ESP_LOG_VERBOSE` log maximum for furble's own code, compiles out the BMI270
IMU driver that the Core, whose part is an MPU6886 or MPU9250, can never probe,
and leaves ESP-IDF components at the INFO maximum; the USB profile keeps their
DEBUG and VERBOSE output (plans/347).

Build a board with its environment name:

```sh
FURBLE_VERSION=dev FURBLE_TEST=0 pio run -e m5stick-s3 -t upload
```

## Cameras

The following vendor modes are implemented in `lib/furble/`. Only Fujifilm
cameras are available for hardware tests; other vendors are covered by code
review and the FauxNY test camera. See the README for the per-model tested list
and the feature matrix.

| Vendor mode | Class | Notes |
| :--- | :--- | :--- |
| Fujifilm (Basic) | `FujifilmBasic` | Older firmware with the token pairing service `91F1DE68`. That service is absent from X100VI 1.31 and X-S20 3.30, so no Basic path is present; use Secure. |
| Fujifilm (Secure) | `FujifilmSecure` | Firmware that requires the status and registration handshake. X100VI 1.30 and later, and X-S20 3.30, are this generation. |
| Canon EOS (Smart) | `CanonEOSSmart` | Smart device pairing. Supports GPS, no manual focus. |
| Canon EOS (Remote) | `CanonEOSRemote` | Remote controller (BR-E1 style) pairing. Focus, no GPS. |
| Nikon | `Nikon` | Remote controller mode works (ML-L7 style, shutter only). Smart mode appears but does not pair. |
| Sony | `Sony` | Sony ZV and most modern Sony bodies. Two advertisement generations are accepted: the 2020 and later bodies set tag 0x22 bit 1 and use the DD30/DD31 location handshake, while the 2019 generation (0xE8 or 0xEC) clears it and gets a direct DD11 write. The location packet needs a 98-byte ATT MTU; the connect path asks for 158 and skips the write instead of failing when the link is narrower. The 2019 generation is covered by the virtual peer only and is untested on hardware. See [plan 359](../plans/359-sony-legacy-generation.md). |
| Ricoh | `Ricoh` | GR IV and GR IV HDF, firmware 1.20. Shutter capture with autofocus and GPS supported. Focus-only control is unsupported. GR III and GR IIIx expose the same BLE service UUIDs but remain uncertified because power and WLAN behaviour differ. GR II is Wi-Fi only. Numeric-comparison pairing displays the camera's six-digit code on the furble screen and is untested on hardware. A body in BLE standby gets one bounded reconnect wake attempt before a shutter press is refused; whether a reconnect actually wakes a GR IV, and how long it takes, is untested on hardware. See [the Ricoh standby gate and wake](protocols/camera-remotes.md#ricoh-standby-gate-and-wake). |
| Panasonic LUMIX | `Lumix` | Implemented from S5II and BGH1 protocol traces. Shutter and GPS with clock are supported. There is no focus opcode, so focus control is disabled. Untested on hardware. |
| PENTAX K-3 Mark III | `Ricoh` | Untested on hardware. The K-3 Mark III and K-3 Mark III Monochrome are matched by the Ricoh service UUIDs or the PENTAX name and use the Ricoh Imaging protocol path unchanged. The K-1, K-1 Mark II, KP, KF and K-70 connect over Wi-Fi only and are not supported. Shutter capture with autofocus and GPS follow the Ricoh class. Focus-only control is unsupported. |
| DJI Osmo Action | `DJIOsmo` | Untested on hardware. Action 4 and Action 5 Pro, from DJI's published R SDK protocol and ESP32 reference. The shutter toggles video recording. Focus control is disabled and GPS is not implemented. Pairing is DJI's own camera approval, not a Bluetooth passkey. |
| FauxNY | `FauxNY` | Software test camera. Enabled by the FauxNY setting for development. |

## GPS units

Location tagging uses a GPS unit on Grove Port A. M5Stack's own receivers are
the AT6668/CASIC family, which the $PCAS and NMEA path covers with no per-unit
protocol code. At GPS start furble sends three identification probes in one
window: a UBX-MON-VER poll, `$PQTMVERNO` for a Quectel part and `$PDTINFO` for a
Unicore part. Whichever one answers decides the configuration backend, and a
receiver that answers none keeps the CASIC and NMEA path with no extra delay.
The stored default baud is 9600; select `Auto` or a fixed 115200 under
`Settings` > `GPS` > `GPS Baud` for the AT6668 units.

Which signal bands a u-blox receiver implements is measured, not assumed. After
MON-VER names the firmware family, furble asks the receiver for the four L5
signal keys with one read-only request: an L1-only M10 refuses it and stays on
L1 for the session, and a dual-band F10 answers with the keys and is configured
for both bands of each enabled constellation. The answer appears as `bands` in
`gps ubx` and as `ubx l1` or `ubx l1+l5` on the GPS receiver page.

| Unit | Chipset | Antenna | furble boards | Wiring | Status |
| :--- | :--- | :--- | :--- | :--- | :--- |
| GPS/BDS Unit v1.1 | AT6668 | Ceramic patch (built in) | All five | Grove Port A | Supported. Indoor reception is marginal because of the patch antenna. |
| Unit-GPS (SMA) | AT6668 | External SMA active antenna | All five | Grove Port A | Supported, drop in, zero wiring change. Recommended fix for weak or indoor reception because of the external antenna. |
| GPS/BDS Unit v1.1 on a CoreS3 | AT6668 | Ceramic patch (built in) | `m5stack-cores3` | Grove Port A (G1 RX, G2 TX) | Hardware-untested. M5Stack labels this unit for Port C; the CoreS3 image reads Port A. |
| Module GPS v2.1 | AT6668 | SMA | Core, Core2 only | M5-Bus module | Planned, not yet in firmware. Needs a Core/Core2 gated port setting before it works. |
| Atomic GPS Base v2.0 | AT6668 | SMA | None | Atom base | Out of scope. furble targets no Atom board. |
| Generic M10 UART module | u-blox MAX-M10S or other M10 | Module dependent | All five | Grove Port A, 3.3 V logic | Simulator-tested, hardware-untested. MAX-M10S runs at 9600 baud and MIA-M10Q at 38400, so select `Auto`. |
| LilyGO T-Watch Ultra | u-blox MIA-M10Q | Built in | `lilygo-twatch-ultra` | On board | Ported in plan 387. The GNSS is on the UBX path through the pin seam; the receiver is on BLDO1, which the image brings up, with VRTC as its backup supply. |
| LilyGO T-LoRa Pager | u-blox MIA-M10Q | Built in | Not a furble board yet | On board | Receiver supported, board not ported. See plan 387. |
| Generic dual-band UART module | u-blox NEO-F10N or other F10 | Dual-band L1/L5 antenna required | All five | Grove Port A, 3.3 V logic | Simulator-tested, hardware-untested. Both bands of each constellation run together and there is no power save mode. See [ublox-neo-f10n.md](components/ublox-neo-f10n.md). |
| LilyGO T-Beam Supreme M10S | u-blox MAX-M10S | SMA | T-Beam Supreme image | On board, RX 9 / TX 8 | Simulator-tested, hardware-untested. Detected by the UBX-MON-VER poll; the factory default 38400 baud needs `Auto` or an explicit 38400. GPIO7 is not an enable on this trim and furble drives no enable pin. |
| LilyGO T-Beam Supreme L76K | Quectel L76K, `$PCAS` | SMA | T-Beam Supreme image | On board, RX 9 / TX 8 | Simulator-tested, hardware-untested. Keeps the NMEA and `$PCAS` backend. GPIO7 is this trim's WAKE_UP input and furble leaves it undriven. |
| Quectel LC76G or LC29H module, or a breakout of one | Quectel LC76G, LC29H | Module dependent | All five | Grove Port A, 3.3 V logic | Simulator-tested, hardware-untested. Detected by `$PQTMVERNO`; configured over `$PAIR` and `$PQTM`. |
| Unicore UC6580 module, or a breakout of one | Unicore UC6580 | Module dependent | All five | Grove Port A, 3.3 V logic | Simulator-tested, hardware-untested. Detected by `$PDTINFO`; configured over `$CFG`. |

The M5Stack Core and the Waveshare ESP32-S3-ETH have no GPS UART. Grove
Port A on the Core is the internal I2C bus that carries the IP5306 and the
MPU6886, so it cannot host a UART, and GPIO13 on the Waveshare is the W5500
SPI clock. Both report the receiver absent, and the GPS setting does not
create one.

The older Mini GPS/BDS Unit is end of life and runs at 9600 baud. `Auto` probes
115200, 9600, 38400, 57600, 19200, and 4800, and requires two checksummed NMEA
sentences before declaring the receiver present. If probing fails, furble marks
the receiver absent, cuts the external rail, and retries once after 60 seconds.

The u-blox support covers detection, NAV-PVT fix and accuracy, constellation
selection, signal band capability, update rate, dynamic model, cyclic tracking
and on/off power save where the firmware has it, RXM-PMREQ software standby,
AssistNow Autonomous and UPD-SOS save-on-shutdown. The M10 firmware implements
L1 signals only; the F10 firmware adds GPS L5, Galileo E5a, BeiDou B2a and QZSS
L5, and has no GLONASS or power-save keys at all. It is verified against a
virtual receiver in the simulator only, both variants; no u-blox hardware has
been tested. A board that keeps the receiver's V_BCKP supplied defines
`FURBLE_GPS_BACKUP_SUPPLY`; no supported board does.
the T-Beam Supreme is the first whose vendor states that the 18650 backs the

The Quectel support covers detection, fix rate (`$PAIR050`), the NMEA sentence
set (`$PAIR062`), the constellation mask (`$PAIR066`), SBAS (`$PAIR410`), the
navigation mode (`$PAIR080`), timed backup mode (`$PAIR650`), restart and the
`$PAIR513` and `$PQTMSAVEPAR` save on shutdown. Three gaps are reported rather
than hidden: `PAIR650` has no setting below 10 seconds, so the 5 second duty
interval is refused; the LC29H (BA, CA, DA, EA) variants do not implement
`PAIR066`, so a constellation change there comes back refused; and an LC29H or
LC79H takes only its dual-band search modes, GPS with Galileo and BeiDou, so any
other mask is refused before it is sent. The Unicore support covers detection,
fix rate (`$CFGNAV`), the NMEA sentence set (`$CFGMSG`), the constellation mask
(`$CFGSYS`, which keeps a dual-frequency part's L5 bands), the dynamic platform
model (`$CFGDYN`, Portable and Stationary only), restart and `$CFGSAVE`. Both
vendors save to flash once after a configuration changes, not on every rail
cycle, and a duty wake does not resend a configuration the flash already holds. UC R1.5 documents no standby
command, so that setting is reported refused on that part, and Pedestrian and
Vehicle have no `$CFGDYN` counterpart and are refused too. Both paths are
verified against virtual receivers in the simulator only; no Quectel or Unicore
hardware has been tested.

One build does not carry the backend at all: `m5stack-core-debug` compiles it out
(`FURBLE_GPS_TEXT=0`) because its fixed OTA slot cannot hold the debug image and
the backend together. That build still reads NMEA from either part and still
configures a u-blox receiver, and it does not send `$PAIR` or `$CFG` commands.
Every other environment keeps the backend.

Source: the M5Stack product pages for each unit (docs.m5stack.com), cross
checked against the firmware GPS support in `src/FurbleGPS.cpp`. The u-blox M10
documents are listed in `plans/implemented/321-ublox-m10-driver.md`, and the
dual-band ones in `plans/512-dual-band-l5.md`. The two text protocols are in
[docs/protocols/gnss-quectel-pair.md](protocols/gnss-quectel-pair.md) and
[docs/protocols/gnss-unicore-cfg.md](protocols/gnss-unicore-cfg.md), and the
driver plan is [plans/388-gnss-vendor-text.md](../plans/388-gnss-vendor-text.md).

## Related references

- [Component reference](components/README.md). One page per chip with the bus, address,
  registers and timing the firmware relies on, and [the board map](components/board-map.md)
  for every pin and address.
- [Protocol reference](protocols/README.md). UBX, CASIC and `$PCAS`, NMEA, the camera
  remote services, IR, MQTT and the companion GATT service.
- [Settings and controls reference](settings-and-controls.md)
- [Console commands reference](console-commands.md)
- [UI walkthrough](ui-walkthrough.md)
- [Candidate hardware catalog](hardware-catalog.md). Board and receiver options
  for a port or a purchase, with GNSS classes, input schemes, and runtime
  estimates. Nothing in the catalog is a support claim.
- [Plan 287](../plans/287-mcu-portability-and-bundle-hardware.md). The porting
  cost, battery model, and GPS fix ladder behind the catalog.
