# Supported hardware

The controllers, cameras, and GPS units furble supports. Taken from the firmware
source and the build configuration. See the project README for the tested camera
list.

## Controllers and build environments

furble defines ten firmware environments. Seven are M5 images: six are the
release images, and the bench-only `m5stack-cores3` is built by CI outside the
release and web installer. M5Unified detects the exact M5 board at runtime, so
one image covers a board family. The other three are LilyGO boards, which
M5Unified cannot detect: each
image carries its board row at compile time and drives its own panel, input and
rails. None of the three is in the release matrix or the web installer, and
none has run on a device. CI builds the T-Deck and T-Watch Ultra images, and the
reproducible build workflow builds the T-Beam Supreme bench image. Every
environment also has a matching `-debug` variant that adds verbose logging and
the USB serial console.

| Build env | Chip | Flash | MQTT | Boards it runs on | Touch | Notes |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| `m5stick-c` | ESP32 | 4 MB | No | M5StickC | No | End of life. |
| `m5stick-c-plus` | ESP32 | 4 MB | No | M5StickC Plus, M5StickC Plus2 (EOL) | No | Plus and Plus2 share the image. The Plus2 is end of life. |
| `m5stick-s3` | ESP32-S3 | 8 MB | Yes | M5StickS3 | No | Native USB Serial/JTAG. PSRAM enabled. Only board with Sleep while connected and Watchdog. |
| `m5stack-core` | ESP32 | 4 MB | No | M5Stack Core (Basic/Gray) | No | No Auto off or Low battery. |
| `m5stack-core2` | ESP32 | 16 MB | Yes | M5Stack Core2, M5Tough (untested) | Yes | PSRAM enabled. On-screen shutter buttons, touch calibration, power-button screen lock. The M5Tough row enables its microSD slot, NS4168 speaker and battery-backed BM8563 RTC alarm wake from the vendor pinmap and schematic, but no Tough hardware has verified them. |
| `m5stack-cores3` | ESP32-S3 | 16 MB | Yes | M5Stack CoreS3; the CoreS3 SE untested | Yes | Bench port with no device run yet; not a release or web installer image. Touch calibration, power-button screen lock. 8 MB quad PSRAM, native USB Serial/JTAG console, AXP2101 battery level, voltage and charge state (no current), FT6336U touch with no front buttons, AW88298 speaker, microSD, BM8563 RTC with no timed wake. GPS on Grove Port A, G1/G2. |
| `waveshare-s3-eth` | ESP32-S3 | 16 MB | Yes | Waveshare ESP32-S3-ETH | No | Display-less wired-Ethernet node. Wi-Fi and BLE 5 on the SoC, W5500 for wired Ethernet. No PMIC, battery, RTC part, IMU or IR, and no software power-off path. Hardware verification remains outstanding. |
| `lilygo-tdeck` | ESP32-S3 | 16 MB | Yes | LilyGO T-Deck and T-Deck Plus | No | A 320x240 ST7789, a polled ESP32-C3 keyboard, a trackball whose roll steps the focus, a MAX98357A speaker and a microSD slot on the panel's SPI bus. No PMIC: battery voltage only from the GPIO4 2:1 divider (ratio from the vendor example, bench UNVERIFIED), with no level, current or charge state. No software power-off, no IR, IMU or RTC part. GPS pins are the Grove UART the T-Deck Plus puts its MIA-M10Q on. |
| `lilygo-twatch-ultra` | ESP32-S3 | 16 MB | Yes | LilyGO T-Watch Ultra | No | A CO5300 AMOLED drawn in portrait at its native 410x502, 8 MB quad PSRAM, an MIA-M10Q GNSS, a MAX98357A speaker and a microSD slot on its own SPI bus. AXP2101 battery level, voltage and charging state, and a software power-off, so Auto off and Low battery are offered. **Input is two keys**: BOOT selects, a click of the power key moves the focus and a 0.8 s hold of the power key goes back. The CST9217 touch is not wired to a board path yet (its vendor-code-derived driver and I2C port adapter are bench-gated groundwork). |
| `lilygo-tbeam-supreme` | ESP32-S3 | 8 MB | Yes | LilyGO T-Beam Supreme (L76K or MAX-M10S trim) | No | Bench port with no device run yet. 8 MB quad PSRAM, AXP2101 battery level, voltage and charge direction, 128x64 1-bit SH1106 OLED, GPS on UART RX 9 / TX 8, 32.768 kHz crystal on XTAL_32K, microSD on its own SPI bus. No touch, IR, LED, speaker or vibration motor. |

The LilyGO T-Beam Supreme is the first non-M5 board. Its image pins M5GFX at the
display-less StampS3 family only to stop M5Unified's board probes; the profile
row comes from the build macro, so the pin never decides what the board is. The
AXP2101 runs through the `lib/hal` register driver on I2C bus 1 (SDA 42,
SCL 41), the OLED through M5GFX's `Panel_SH110x` on bus 0 (SDA 17, SCL 18) with
the address probed at 0x3C and then 0x3D, and the GPS UART pins are the row's
own (RX 9, TX 8). ALDO4 is the receiver's rail and the only rail furble
switches. No enable pin is driven: GPIO7 is the L76K's WAKE_UP and pin 5 of the
MAX-M10S is EXTINT, so a shared image leaves it alone. The microSD slot is on
its own SPI bus (SCK 36, MISO 37, MOSI 35, CS 47), which the SD service brings
up itself. The SX1262 and the QMI8658 are not used, the RTC part is not read (the wiki calls it
a PCF85063ATL, the schematic a PCF8563), and the board row keeps the
conservative RTC and GPS-backup answers until the bench items in plan 390
close. Every claim above is from the LilyGO wiki page or the vendor factory
code, not from a device run.

The Waveshare ESP32-S3-ETH is a mains or PoE node. Its board row reports no
battery, no PMIC, no RTC part, no IR emitter, no IMU and no software power-off
path: there is no PMIC, no battery and no switchable rail to cut, so a
power-off request is refused rather than leaving the node in a deep sleep with
no wake source. A microSD slot is wired to GPIO 4 to 7, but no card-select pin
is mapped, so the profile reports no SD slot. Wi-Fi and BLE 5 work alongside
the wired link, and the optional PoE module feeds the same net as USB VBUS, so
firmware cannot tell which supply is present.

The developer-only `esp32-s3-headless` profile uses the documented 8 MB
ESP32-S3-DevKitC-1 board and also includes MQTT. The 4 MB profiles omit the
MQTT implementation, component dependencies, settings, and console capability.

## Cameras

Only Fujifilm cameras are available for hardware tests. Other vendors are covered
by code review and the FauxNY test camera.

| Vendor mode | Notes |
| :--- | :--- |
| Fujifilm (Basic) | Older firmware with the token pairing service `91F1DE68`. That service is absent from X100VI 1.31 and X-S20 3.30, so no Basic path is present; use Secure. |
| Fujifilm (Secure) | Firmware that requires the status and registration handshake. X100VI 1.30 and later, and X-S20 3.30, are this generation. |
| Canon EOS (Smart) | Smart device pairing. Supports GPS and AF-only focus. The AF writes come from Camera Connect evidence and await hardware validation; manual lens focus is not available. |
| Canon EOS (Remote) | Remote controller pairing. Focus, no GPS. |
| Nikon | Remote controller mode works (shutter only). Smart mode appears but does not pair. |
| Sony | Sony ZV and most modern Sony bodies. Two advertisement generations are accepted: 2020 and later bodies set tag 0x22 bit 1 and use the DD30/DD31 location handshake, while the 2019 generation (0xE8 or 0xEC) clears it and gets a direct DD11 write. The 2019 generation is covered by the virtual peer only and is untested on hardware. |
| Ricoh | GR IV and GR IV HDF, firmware 1.20. Shutter capture with autofocus and GPS supported. Focus-only control is unsupported. GR III and GR IIIx expose the same BLE service UUIDs but remain uncertified because power and WLAN behaviour differ. GR II is Wi-Fi only. Numeric-comparison pairing displays the camera's six-digit code on the furble screen and is untested on hardware. A body in BLE standby gets one bounded reconnect wake attempt before a shutter press is refused; whether a reconnect actually wakes a GR IV, and how long it takes, is untested on hardware. |
| Panasonic LUMIX | Implemented from S5II and BGH1 protocol traces. Shutter and GPS with clock are supported. There is no focus opcode, so focus control is disabled. Untested on hardware. |
| PENTAX K-3 Mark III | Untested on hardware. The K-3 Mark III and K-3 Mark III Monochrome are matched by the Ricoh service UUIDs or the PENTAX name and use the Ricoh Imaging protocol path unchanged. The K-1, K-1 Mark II, KP, KF and K-70 connect over Wi-Fi only and are not supported. Shutter capture with autofocus and GPS follow the Ricoh class. Focus-only control is unsupported. |
| DJI Osmo Action | Untested on hardware. Action 4 and Action 5 Pro, from DJI's published R SDK protocol and ESP32 reference. The shutter toggles video recording. Focus control is disabled and GPS is not implemented. Pairing is DJI's own camera approval, not a Bluetooth passkey. |
| FauxNY | Software test camera for development. |

## GPS units

Location tagging uses an M5Stack GPS unit on Grove Port A. M5Stack's own
receivers are the AT6668/CASIC family, which the $PCAS and NMEA path covers with
no per-unit protocol code. A u-blox receiver is detected at GPS start by a
UBX-MON-VER poll and configured over UBX; any other receiver keeps the CASIC and
NMEA path. The stored default baud is 9600; select `Auto` or a fixed 115200
under `Settings` > `GPS` > `GPS Baud` for the AT6668 units. Which signal bands a
u-blox receiver implements is measured from the receiver itself: an L1-only M10
refuses the L5 capability request and stays on L1, and a dual-band F10 answers
and runs both bands of each constellation it enables.

| Unit | Chipset | Antenna | furble boards | Wiring | Status |
| :--- | :--- | :--- | :--- | :--- | :--- |
| GPS/BDS Unit v1.1 | AT6668 | Ceramic patch | All five | Grove Port A | Supported. Indoor reception is marginal. |
| Unit-GPS (SMA) | AT6668 | External SMA active antenna | All five | Grove Port A | Supported, drop in. Recommended for weak or indoor reception. |
| GPS/BDS Unit v1.1 on a CoreS3 | AT6668 | Ceramic patch | `m5stack-cores3` | Grove Port A (G1 RX, G2 TX) | Hardware-untested. M5Stack labels this unit for Port C; the CoreS3 image reads Port A. |
| Module GPS v2.1 | AT6668 | SMA | Core, Core2 only | M5-Bus module | Planned, not yet in firmware. |
| Atomic GPS Base v2.0 | AT6668 | SMA | None | Atom base | Out of scope. furble targets no Atom board. |
| Generic M10 UART module | u-blox MAX-M10S or other M10 | Module dependent | All five | Grove Port A, 3.3 V logic | Simulator-tested, hardware-untested. MAX-M10S runs at 9600 baud and MIA-M10Q at 38400, so select `Auto`. |
| LilyGO T-Watch Ultra | u-blox MIA-M10Q | Built in | `lilygo-twatch-ultra` | On board | Ported in plan 387. The GNSS is on the UBX path through the pin seam; the receiver is on BLDO1, which the image brings up, with VRTC as its backup supply. |
| LilyGO T-LoRa Pager | u-blox MIA-M10Q | Built in | Not a furble board yet | On board | Receiver supported, board not ported. See plan 387. |
| Generic dual-band UART module | u-blox NEO-F10N or other F10 | Dual-band L1/L5 antenna required | All five | Grove Port A, 3.3 V logic | Simulator-tested, hardware-untested. Both bands of each constellation run together, and there is no power save mode. |

The M5Stack Core and the Waveshare ESP32-S3-ETH have no GPS UART. Grove
Port A on the Core is the internal I2C bus that carries the IP5306 and the
MPU6886, so it cannot host a UART, and GPIO13 on the Waveshare is the W5500
SPI clock. Both report the receiver absent, and the GPS setting does not
create one.

The older Mini GPS/BDS Unit is end of life and runs at 9600 baud. `Auto` probes
115200, 9600, 38400, 57600, 19200, and 4800, and requires two checksummed NMEA
sentences before declaring the receiver present. If probing fails, furble marks
the receiver absent, cuts the external rail, and retries once after 60 seconds.

The u-blox M10 support covers detection, NAV-PVT fix and accuracy,
constellation selection, update rate, dynamic model, cyclic tracking and on/off
power save, RXM-PMREQ software standby, AssistNow Autonomous and UPD-SOS
save-on-shutdown. It is verified against a virtual M10 in the simulator only; no
M10 hardware has been tested. A board that keeps the receiver's V_BCKP supplied
defines `FURBLE_GPS_BACKUP_SUPPLY`. No supported board defines it yet: the
T-Beam Supreme is the first whose vendor states that the 18650 backs the
receiver, but the pin-level path is traced only on the L76K sheet and the
define waits for a bench check.

## Related pages

- [Settings Reference](Settings-Reference)
- [Console Commands](Console-Commands)
- [UI Walkthrough](UI-Walkthrough)
