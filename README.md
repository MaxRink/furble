# furble - ***F***lexible ***U***nified ***R***emote ***B***luetooth ***L***ow ***E***nergy

[![PlatformIO CI](https://github.com/MaxRink/furble/actions/workflows/main.yml/badge.svg?branch=master)](https://github.com/MaxRink/furble/actions/workflows/main.yml)

## About this fork

This is a friendly fork of [gkoh/furble](https://github.com/gkoh/furble),
which does the hard work this fork builds on. Every change here is offered
upstream as a pull request. The fork exists because development moves faster
than review, and because some changes need soak time before they are ready
for everyone.

What this fork adds over upstream right now:
- Power work for the M5StickS3: BLE modem sleep, light sleep while connected,
  a CPU speed setting, and PSRAM support that also fixes out of memory crashes
- Battery percent, voltage, current and a runtime estimate
- GPS data reachable while connected, receiver configuration (update rate,
  sentences, constellations), and a raw NMEA page
- A bulb timer for long exposures
- An intervalometer, IR shutter trigger, and audible, visual and haptic feedback
- A camera pairing dialog that shows the six-digit numeric-comparison code
- SD card GPX track logging and settings backup
- Diagnostics pages: device info, power state, reset reason, heap
- BLE scan duty cycle and scan timeout settings
- A USB serial console for developers and test automation
- A host SDL simulator for the UI with clickable on-screen physical buttons
  (see the [simulator reference](docs/sim.md)), plus Android and Apple
  companion apps
- Companion camera management: list saved cameras, select Multi-Connect targets,
  and connect or disconnect them from the phone
- A simulator-tested IMU spirit level and live IMU diagnostics page. Enable it
  under Settings > Sensors; the Level page appears while connected.
- Software IMU gestures: configurable tap or shake display wake and an optional
  debounced double-tap shutter trigger, under Settings > Sensors > Gestures.
  Both are off by default and are simulator-tested through the same
  accelerometer seam the firmware reads.
- Plan documents for every change under `plans/`, and CI on every pull request

Use this fork if you want battery life on a StickS3, the newest features, or
the developer tooling, and you accept that changes land here first with less
soak time. Use upstream if you want the most settled firmware and release
process.

A Bluetooth wireless remote shutter release originally targeted at Fujifilm mirrorless
cameras. furble now supports:
- Fujifilm
- Canon
- Ricoh
- Nikon
- Sony

The remote uses the camera's native Bluetooth Low Energy interface thus additional
adapters are not required.

### Companion camera management

The companion BLE service exposes the Cameras characteristic at
`b57f4f63-087b-4740-b71d-8262cf26ebbc`. A companion can list the saved camera
catalog, select or deselect stable camera IDs for Multi-Connect, and request a
connect or disconnect. Camera state records include saved, selected,
active-target, and connected flags, progress, RSSI while connected, state, and
the camera name. A scan remains separate from the saved catalog, and a connect
request is reported busy while scanning or another connect is in flight. The
Apple package also builds `furble-companion-cli`, a macOS terminal client that
uses the same protocol, auth and BLE core for scan/status, phone-GPS fallback,
shutter/focus testing and long-running read-only battery CSV monitoring. It
also accepts `--transport usb` for the StickS3 CDC console: `scan`, `status`,
`cameras`, `monitor` and `password status` work over USB, and the monitor writes
the same CSV columns as BLE with a 5 s console command timeout. The USB monitor
reopens a lost port, records ROM reset lines and app restarts as CSV markers,
and resets a chip stuck in ROM download mode only with `--usb-hard-reset`.
Companion links
use an encrypted, bonded LE Just
Works link and authenticate with the companion password; set a password before
using the app in an untrusted area. An unknown inbound BLE link is retained
because the server is shared with camera name discovery; it can delay reconnect
advertising until it disconnects. Reconnect advertising runs at 100 ms for 60 s
after enable, boot, a disconnect or any button press, then at 1022.5 ms; press
any button if the app cannot find the device. The first enable needs 8,320 bytes of free
internal RAM; below that the companion stays off with a log line instead of
resetting the device. See [the companion reference](docs/companion.md)
for the packet layout, USB limits, pairing behavior, and the battery observation
procedure.

furble is developed on ESP32 devices as a PlatformIO project.

## M5StickC Plus2 (Dark theme)

![furble - Dark - M5StickC Plus2](https://github.com/user-attachments/assets/9888e348-1476-4d5e-bd47-3c03b87f062a)

## M5Core2 (Default theme)

![furble - Default - M5Core2](https://github.com/user-attachments/assets/0e60cff4-fc1b-4345-b0fc-5d85be0a705d)

## Supported Cameras

The following devices have been tested and confirmed to work:
- Fujifilm
   - Fujifilm GFX100 II ([@matthudsonau](https://github.com/matthudsonau))
   - Fujifilm GFX100RF ([@GFXUser101](https://github.com/GFXUser101))
   - Fujifilm GFX100S ([@adrianuseless](https://github.com/adrianuseless))
   - Fujifilm GFX100S II ([@GFXUser101](https://github.com/GFXUser101))
   - Fujifilm GFX50S II ([@TomaszLojewski](https://github.com/TomaszLojewski))
   - Fujifilm X-E4 ([@Rediwed](https://github.com/Rediwed))
   - Fujifilm X-E5 ([@daniel-ch73](https://github.com/daniel-ch73))
   - Fujifilm X-H1
   - Fujifilm X-H2S ([@val123456](https://github.com/val123456))
   - Fujifilm X-S10 ([@dimitrij2k](https://github.com/dimitrij2k))
   - Fujifilm X-S20 (Secure profile from 3.30) ([@kelvincabaldo07](https://github.com/kelvincabaldo07))
   - Fujifilm X-T200 ([@Cronkan](https://github.com/Cronkan))
   - Fujifilm X-T3 ([@ubuntuproductions](https://github.com/ubuntuproductions))
   - Fujifilm X-T30
   - Fujifilm X-T4 ([@TomaszLojewski](https://github.com/TomaszLojewski))
   - Fujifilm X-T5 ([@stulevine](https://github.com/stulevine))
   - Fujifilm X100V
   - Fujifilm X100VI (Secure profile; secure connection and shutter command verified, physical capture pending)
- Canon
   - Canon EOS M6 ([@tardisx](https://github.com/tardisx))
   - Canon EOS R6 Mark II ([@hijae](https://github.com/hijae))
   - Canon EOS RP ([@wolcano](https://github.com/wolcano))
   - Canon PowerShot G9 X Mark II ([@Mich2e](https://github.com/Mich2e))
- Ricoh
   - Ricoh GR IV HDF ([@sky18Dragon](https://github.com/sky18Dragon)). Firmware 1.20
     was audited statically; the corrected GPS geotag write still awaits hardware
     validation.
   - Numeric-comparison pairing displays the camera's six-digit code on the
     furble screen before confirmation. Untested on hardware: the modal, the
     layout and the injected answer are covered by the host peer handshake and
     the simulator, but no GR IV has run it on a bench yet.
   - A GR IV in BLE standby keeps the link up and still reports CameraPower ON,
     so a shutter press is gated on a fresh OperationMode read and no capture is
     written unless it reports CAPTURE. A standby body instead gets one wake
     attempt: furble drops the link, reconnects with a five second connect
     timeout, and then polls a fresh CAPTURE reading for up to two seconds
     before allowing the capture writes. If the body does not report CAPTURE,
     the press is refused and the connection stays up. The reconnect repeats the
     connect-path identification and subscription writes, and a body that stalls
     the security handshake can hold the press longer than those two budgets.
     Untested on hardware: no bench run has shown that a reconnect wakes a GR
     IV, or how long the body needs.
- Nikon
   - Nikon COOLPIX B600
   - Nikon Z6 III ([@herrfrei](https://github.com/herrfrei))
- Sony
   - Sony ZV-1F
   - Sony ILCE (2019 generation, e.g. ILCE-7RM4): discovery, pairing and
     location delivery are implemented and covered by the virtual peer, but no
     body of this generation has been tested on hardware

Panasonic LUMIX support is implemented from public protocol traces of the S5II
and BGH1. It is host and simulator tested only. No LUMIX body has been tested
on hardware.

The PENTAX K-3 Mark III and K-3 Mark III Monochrome are matched by the Ricoh
service UUIDs or the PENTAX name and driven by the shared Ricoh Imaging class.
The K-1, K-1 Mark II, KP, KF and K-70 connect over Wi-Fi only and are not
supported. DJI Osmo Action 4 and Action 5 Pro support is implemented from
DJI's published protocol and ESP32 reference. Both are covered by host tests,
and the simulator covers DJI and the shared Ricoh path. No PENTAX or DJI body
has been tested on hardware.

## Table of Features

| Camera             | Scanning | Pairing | Shutter Release | Focus   | GPS     |
| :---:              | :---:    | :---:   | :---:           | :---:   | :---:   |
| Fujifilm X & GFX   | ✔️        | ✔️       | ✔️               | ✔️[^1]   | ✔️       |
| Canon EOS (Remote) | ✔️        | ✔️       | ✔️               | ✔️       | :x:[^2] |
| Canon EOS (Smart)  | ✔️        | ✔️       | ✔️               | ✔️[^5]   | ✔️       |
| Ricoh              | ✔️        | ✔️       | ✔️[^3]           | :x:[^4]  | ✔️       |
| Nikon (Remote)     | ✔️        | ✔️       | ✔️[^3]           | :x:[^2] | :x:[^2] |
| Nikon (Smart)      | ✔️        | :x:     | :x:             | :x:     | :x:     |
| Sony ZV            | ✔️        | ✔️       | ✔️               | ✔️       | ✔️       |
| Sony ILCE (2019)[^11] | ✔️     | ✔️       | ✔️               | ✔️       | ✔️       |
| Panasonic LUMIX[^6] | ✔️       | ✔️       | ✔️               | :x:[^2] | ✔️       |
| PENTAX K-3 III[^7] | ✔️        | ✔️       | ✔️[^3]           | :x:[^4]  | ✔️       |
| DJI Osmo Action[^8] | ✔️       | ✔️       | ✔️[^9]           | :x:[^2] | :x:[^10] |

[^1]: see [#99](https://github.com/gkoh/furble/discussions/99)
[^2]: Non-existent
[^3]: Auto-shutter release only, no manual exposure control
[^4]: Focus-only controls are unsupported and do not send a camera command.
The supported shutter command performs an immediate capture with autofocus.
[^5]: AF-only control is implemented from Camera Connect evidence (separate
`00 03` AF on and `00 04` AF off writes) and awaits hardware validation. It is
not manual lens focus.
[^6]: Untested on hardware. Pairing is the LUMIX session registration, not SMP
bonding. A fresh S5II may still need a Lumix Sync first-pair flow.
[^7]: Untested on hardware. Uses the Ricoh Imaging protocol path unchanged;
see [plan 73](plans/implemented/73-pentax-k.md).
[^8]: Untested on hardware. Action 4 and Action 5 Pro. Pairing is DJI's own
first-pair verification and camera approval, not a Bluetooth passkey.
[^9]: Each press toggles video recording start and stop. furble sends no
still capture command.
[^10]: Not implemented. DJI's GPS direction is camera to remote, the opposite
of furble's geotag push, so location updates are a no-op.
[^11]: Untested on hardware. The 2019 generation clears tag 0x22 bit 1 in its
advertisement, which earlier firmware treated as a non-camera, and it exposes
neither DD30 nor DD31, so furble writes the DD11 location packet directly. A
refused or impossible location write is a logged no-op, never an error. See
[plan 359](plans/359-sony-legacy-generation.md).

For contributor research across all implemented camera families, see the
[camera protocol research library](docs/camera-research/README.md). It records
source pins, protocol conflicts, and future capture targets, not additional
supported-camera claims.

## Supported Controllers

Initially targeted at the M5StickC, the following controllers are supported:
* M5StickC (EOL)
* M5StickC Plus
* M5StickC Plus2 (EOL)
* M5StickS3
* M5Core Basic
* M5Core2 (8 MB PSRAM enabled)
* M5Tough (untested)
* M5Stack CoreS3 (ESP32-S3, bench port, no device run yet; the CoreS3 SE untested)

Three [LilyGO](https://lilygo.cc/) boards are also supported, with their own
image each because M5Unified cannot detect them. None has run on a device yet:
* LilyGO T-Deck, and the T-Deck Plus which shares its image and adds the GNSS.
  Its trackball steps the focus and its keyboard's Enter and Backspace select
  and go back; the microSD slot is on the panel's SPI bus. The GPIO4 divider
  reports battery voltage only (no level, current or charge state).
* LilyGO T-Watch Ultra, drawn in portrait at the AMOLED's native 410x502. BOOT
  selects, a click of the power key moves the focus and a 0.8 s hold goes back;
  its CST9217 touch controller is not wired to a board path yet (the
  vendor-code-derived driver and I2C port adapter are bench-gated groundwork).
  The AXP2101 reports the battery and
  powers the watch off. Its microSD slot has an SPI bus of its own.
* LilyGO T-Beam Supreme (128x64 OLED, BOOT and the PMIC key, microSD on its own
  SPI bus). Its receiver is detected at runtime, so an L76K and a MAX-M10S unit
  share the image.

furble builds six release firmware images, one per M5 board environment and the
Waveshare ESP32-S3-ETH hub. M5Unified detects the exact M5 board at runtime, so
one image covers a board family. The M5Tough is not a build environment. It
shares the M5Core2 image through M5Unified board detection, but it has not been
verified on hardware. The M5Stack CoreS3 has its own `m5stack-cores3`
environment: M5Unified detects it and drives its AXP2101, panel, touch and
speaker, CI builds it, and it is not a release or web installer image until a
unit has been run. It has no front buttons, so the touch layout is its input,
with the power-button screen lock of the Core2. A CoreS3 SE runs the image with
touch and no battery, SD card, speaker or RTC support, untested.
The three LilyGO images are single-board and are not in
the release, Pages or web-installer matrices: CI builds `lilygo-tdeck` and
`lilygo-twatch-ultra` with their `-debug` profiles, and the reproducible build
workflow builds the `lilygo-tbeam-supreme` bench environment and its `-debug`
profile. Each answers with its compile-time board row and takes its wiring
from its facts row in `include/FurbleLilyGo.h`; the T-Watch Ultra and the T-Beam
Supreme run their AXP2101 rail plan through `lib/hal` on the shared I2C adapter,
and the T-Beam drives its SH1106 through M5GFX's `Panel_SH110x`. See
[docs/supported-hardware.md](docs/supported-hardware.md) for the board to
environment matrix and the bench items a device still needs. Hardware that is not supported but is a candidate for a
port or a purchase is catalogued in
[docs/hardware-catalog.md](docs/hardware-catalog.md), with GNSS classes, input
schemes, and runtime estimates. The catalog is not a support claim.

## Installation

### Easy Install

The simplest way to get started is with the
[furble browser installer](https://maxrink.github.io/furble/).
It flashes a supported M5Stack device from a desktop browser.

### Browser flashing

The installer uses Web Serial. Use Chrome or Edge on a desktop computer with a
data-capable USB cable. Safari and Firefox do not provide the required browser
interface.

1. Connect the M5Stack device to the computer.
2. Open the [furble browser installer](https://maxrink.github.io/furble/).
3. Select the device model and click `Install`.
4. Approve the serial port when the browser asks.

Each published manifest covers one chip family, so the installer refuses an
image that does not match the selected model and keeps the Connect button
disabled until it has checked. M5StickC, M5StickC Plus, M5Stack Core and
M5Stack Core2 are ESP32; M5StickS3 and the Waveshare ESP32-S3-ETH are ESP32-S3.
Pick the exact model: the two families load their bootloader at different
offsets. See [docs/web-installer.md](docs/web-installer.md).

For M5StickS3, the installer first opens the running developer-console image
and requires all PMIC safety acknowledgements before it offers the firmware
port. Approve the same port again to continue flashing. If the running image
does not answer, follow the physical battery-power-loss recovery procedure
shown by the installer. This prevents a retained PMIC watchdog or download
lock from making a serial upload unsafe.

If the installer offers to erase the device, decline to keep existing settings
and paired cameras. Accept the erase when starting from a clean device.

### Browser provisioning

The installer's "WiFi and settings provisioning" step sets the WiFi credentials,
the companion password, the theme, TX power and, on the 8 MB and 16 MB boards,
the MQTT broker settings. Tick "Debug build" before installing, because the step
drives the debug console and a release image has no console. Fill in the form,
then click "Send provisioning" and approve the serial port. The page encodes one
provisioning blob and sends it as a single console command, so the firmware
validates every field exactly as it does for a typed command.

The step writes settings and never erases NVS, so running it again is the way to
retry or to change a value. A field the firmware cannot apply on that board is
reported as deferred instead of as applied.

### PlatformIO

PlatformIO does everything assuming things are installed and connected properly.
In most cases it should be:
- clone the repository
- plug in the M5StickC
    - `platformio run -e m5stick-c -t upload`
- OR plug in M5StickC Plus/Plus2
    - `platformio run -e m5stick-c-plus -t upload`
- OR plug in the M5Stack Core2
    - `platformio run -e m5stack-core2 -t upload`

More details are in [Getting Started](docs/wiki/Getting-Started.md) and [CONTRIBUTING.md](CONTRIBUTING.md).

MQTT is compiled only for the documented 8 MB and 16 MB profiles: M5StickS3,
M5Stack Core2, and Waveshare ESP32-S3-ETH (plus the 8 MB headless S3 profile).
The 4 MB M5StickC, M5StickC Plus, and M5Stack Core images omit MQTT and its
component dependencies so their two OTA slots retain their fixed size.

MQTT is off by default and is configured with `settings set` in a debug build.
`mqtt_uri` accepts `mqtt://host:1883` or `mqtts://host:8883`; WebSocket MQTT is
not part of the product contract because no firmware build enables that
transport. The 10 KiB owner is created only at 18,432 free / 12,288 largest
internal bytes (21,504 free for `mqtts://`). After the owner exists, plain
`mqtt://` uses a 3 KiB worker, 1,536-byte network and outbox buffers, and
8,192 / 4,096 to start; `mqtts://` keeps the 6 KiB TLS worker and requires
11,264 / 7,168. The 9,392-byte command event queue is placed in PSRAM when it
is available and falls back to internal RAM, where the start floor includes
the queue. The saved camera list loads on connect, not at initialization.
`mqtt_ha` is cached when the MQTT settings reload, so a change takes effect on
the next reload. Home Assistant discovery is optional and is skipped below
10,240 / 4,096 after the camera list loads; the broker link and command path
stay up when discovery is skipped. See
[MQTT and Home Assistant](docs/settings-and-controls.md#mqtt-8-mb-debugconsole-builds)
for the full setting list.

The hub also accepts `cmd/ota` with `status`, `check`, `check <url>`, `abort`
or an HTTPS URL, and reports progress and the final result on `state/ota`.
Updates are refused while a camera session or the intervalometer is active, on
a down link, below 30 percent battery unless a positive VBUS reading shows
external power, and when the release is not newer or does not fit the inactive
slot. A `check` during a running update is refused as busy. The payload, the
reasons and the retained policy are in
[MQTT and Home Assistant](docs/protocols/mqtt.md#ota-command-and-status). No
HTTPS download is linked in this build, so the topic reports
`transport_unavailable` and `ota status` still shows the last attempt and the
boot rollback verdict.

Every dual-OTA image checks its own health at boot. An image the bootloader
started as pending verification is marked valid once NVS, the platform, BLE,
the control task, 100 UI or headless loop passes and the internal heap floor
all pass after 20 seconds of uptime, so WiFi, MQTT and the boot autoconnect
have run first. A gate still failing 60 seconds after boot logs its name and
returns the device to the previous slot, and a pending image that crashes or
is reset before it is marked valid falls back too. That includes a power-off
or a restart during the first 20 seconds of a healthy update. A factory image
and an image already marked valid are never written. The verdict is logged
under `ota_boot` and is not yet published on `state/ota`; see
[MQTT and Home Assistant](docs/protocols/mqtt.md#ota-command-and-status).

The same 8 MB and 16 MB profiles include an opt-in authenticated HTTPS WebUI.
It stays closed until a companion password is configured. On the M5StickS3
debug image, WiFi plus Bluetooth left about 6.8 KiB of internal RAM free before
the WebUI budget work. The 8 KiB main-stack experiment measured 30,007 free /
28,660 largest with MQTT off before it overflowed on hardware. After plan 311
the StickS3 runs a 12 KiB main stack, which leaves an inferred 25,911 free with
the WebUI off. The server still refuses to start
below its measured floor (20,480 free / 12,288 largest) with a log line instead
of resetting the device. A TLS identity first generated at runtime needs 20,864
free / 12,672 largest; below that HTTPS stays closed until a reboot. The
StickS3 is not a supported WebUI target until a TLS handshake, a settings write and a soak pass
succeed on hardware. Core2 (PSRAM enabled since plan 314), the headless S3
profile and the Waveshare profile keep mbedTLS and NimBLE host memory in PSRAM
and are expected to have more headroom. See [WebUI and REST API](docs/webui.md) for
the budget table, setup, certificate verification and the route contract.

### Debug builds (developers)

`pio run -e m5stick-s3-debug-ble` adds a read-only, unencrypted BLE status
service for bench diagnosis; `tools/ble_debug.py` reads it with `bleak`. It is
not part of the production companion contract.

Every board has an optional `<board>-debug` environment, for example
`m5stick-s3-debug`. These are built with `build_type = debug` and with
`LOG_LOCAL_LEVEL=ESP_LOG_VERBOSE`, so `ESP_LOGD` and `ESP_LOGV` in furble
sources are compiled in. They share the release `sdkconfig` of the board they
extend, except for the Core USB fallback's single-factory partition fragment.
Normal CI builds the six release environments and their mandatory debug
profiles. Releases publish the six release images and the five OTA-compatible
debug images; the Core USB single-factory debug profile remains developer-only.

Build, flash and watch the log:
- `platformio run -e m5stick-s3-debug -t upload`
- `platformio device monitor -e m5stick-s3-debug`

The runtime log level still starts at `INFO` because `CONFIG_LOG_DEFAULT_LEVEL`
is `3` in the committed `sdkconfig` files. Call
`esp_log_level_set("*", ESP_LOG_VERBOSE)`, or type `log * verbose` at the
console, to lift it. The level cannot exceed what each file compiled in. The
debug envs compile with `-DLOG_LOCAL_LEVEL=ESP_LOG_VERBOSE`, so no `sdkconfig`
change is needed. `m5stack-core-debug` applies it to furble's own `src/` and
`lib/` only, to fit its OTA slot; use `m5stack-core-usb-debug` for ESP-IDF
component debug output on the Core.

The M5StickS3 is an ESP32-S3, which has a built-in USB-Serial/JTAG peripheral on
GPIO19 and GPIO20. Its debug environment selects `debug_tool = esp-builtin`, so
source level debugging over the USB-C port needs no extra hardware:
- `platformio debug -e m5stick-s3-debug`

Log output already reaches that port as the secondary console,
`CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG` is set in `sdkconfig.m5stick-s3`,
so the monitor works over the same cable.

The debugger halts the CPU. An active camera connection will drop while you sit
on a breakpoint, and the task watchdog will complain. It logs rather than
reboots.

The other boards are plain ESP32 and reach the host through a USB to UART
bridge. They have no JTAG peripheral, so their debug environments give verbose
logging and unoptimised code only. There are no breakpoints on a StickC.

The 4 MB M5Stack Core also has a developer-only `m5stack-core-usb-debug`
environment. It uses one large factory app partition when the normal Core debug
image no longer fits its dual-OTA slot. Flash it over the Core USB-UART bridge;
it has no wireless update or rollback path and is not published by the release
or web installer. Normal CI builds it and the dual-OTA Core debug profile as
mandatory Core debug lanes. The partition keeps NVS at its existing address, so
do not erase the chip when preserving settings and camera bonds matters.

### Serial console (developers)

The debug environments also set `-DFURBLE_CONSOLE=1`, which builds a text
console onto the same USB port that carries the log. It exists so a developer or
a host script can drive furble without walking the menu tree by hand. None of
the six release board images contains it, so a shipped board has nothing to
enable and nothing to switch off. The release artifacts also carry the matching
`-debug` image for every board except `m5stack-core`, and those do contain it.
The `esp32-s3-headless` developer hub environment enables it too, and the
reproducible workflow builds that one.

Open it with `platformio device monitor -e m5stick-s3-debug` and type `help`.
Log output shares the port, so `log * warn` is usually the first thing worth
typing. Every command prints one fact per line as `key: value`, so a host script
can parse it with a split on the first colon.

Development builds identify their source as `dev+g<revision>` in the About
page, companion BLE Device Information, and the `version` command. The revision
is Git's unambiguous abbreviation of at least eight characters. A dirty checkout
adds the deterministic `.dirty` suffix; explicit release versions are shown
unchanged.

```
version                             firmware and IDF version
boot timing                         last boot timeline and mark deltas
status                              state, targets, uptime, heap, memory pressure, battery, reset reason
crash [last]                        previous-boot crash record, see docs/crash-diagnostics.md
                                    adds crash.alloc_* lines after a failed allocation
power                               power stats, CSV log, off; a display-less build refuses off
perf                                task, heap, and LVGL performance
heap trace start [n] | stop | dump  heap allocation trace (debug images)
gps                                 GPS status and control, eg. gps send PCAS12,10
gps raw on|off                      mirror decoded NMEA to the console
gps raw hex on|off                  mirror every receiver UART chunk as hex
gps raw send <hex bytes>            write exact bytes to the receiver UART
gps binary <class> <id> <bytes>     send a CASIC frame; 256-byte line, 64 arguments
gps ubx                             u-blox M10 receiver, fix accuracy and configuration
imu status | scale [value]          IMU diagnostic, gesture calibration
motion status | scale [value]       motion source and software calibration
time status | flush                 UTC and local wall clock, or persist before shutdown
wifi status                         WiFi state, access point, IP, attempts, retry delay and stop reason
wifi set ssid|psk <value>           save WiFi credentials (passphrases stay masked)
wifi enable|disable                 enable or disable station reconnects
wifi connect|disconnect|forget      control the saved station credentials
ntp status                          NTP state, server, sync time and offset
ntp set server <host>               save the NTP server
ntp enable|disable|sync             control or request an NTP synchronization
settings list | get | set           read and write non-secret settings
provision <hex|base64 TLV blob>     apply a provisioning bundle
companion start|stop|status        pairing window, stop, or persisted/live/bond state
companion reidentify               rotate the LE address and drop only the companion bond
companion password set | clear | status manage the companion password without revealing it
ui audit | page | back             inspect or navigate the current page
cameras list | status               saved cameras, or the active targets
pair <scan-index>                  pair a live scan result
delete <index> | all               remove saved cameras
multiconnect list|select|deselect|clear manage saved selection
connect [index]                     no index uses the multi-connect selection
disconnect
interval start | stop | status       Timer page workflow
bulb start | stop | status           Bulb page workflow
display status | mode | brightness   display workflow
mqtt status | connect | disconnect | discovery clear
ota status                         last OTA attempt, boot rollback (MQTT builds)
shutter press | release | hold <ms>
focus press | release
ir fire [protocol]                  fire the IR emitter
scan start | stop | list
bt scan | explore | pair | journal   Bluetooth diagnostics
feedback test <event>               play a feedback pattern
flash prepare | cancel              PMIC watchdog preflight and restore
log <tag> <level>
debug <subsystem>                   dump internal state
reboot
```

The full command reference, with every subcommand, is in
[docs/console-commands.md](docs/console-commands.md).

`boot timing` prints the retained boot timeline with one row per init stage and
the cycle-counter reset estimate. The measured StickS3 baseline, the expected
per-board numbers, and the PSRAM memory-test tradeoff are in
[docs/boot-timing.md](docs/boot-timing.md).

`cameras list` reports both the list position and `saved_index`. A scan can
rediscover a saved camera at a different list position, so feed `saved_index`
to `connect` rather than the scan-list index.

MQTT actuator commands must be published with retain off. Retained commands
under `BASE/ID/cmd/` are rejected so reconnects cannot replay a shutter or
other actuator. A clean MQTT disconnect enqueues retained `offline` and waits
briefly for its broker acknowledgement before teardown; it tears down on
acknowledgement or timeout. A timeout does not prove broker delivery; the last
will covers an unclean loss.

UI workflow requests are queued. A request the UI accepts prints
`completed: <verb>`; one it rejects prints `failed: <verb>: <reason>` and
returns a non-zero command code. If a bounded wait reports a pending unknown
outcome, the operation may still execute later; do not blindly retry a
timed-out destructive command.

On the display-less Waveshare ESP32-S3-ETH, `status` reports battery level and
voltage as unknown and current as unavailable. It does not infer USB or
optional PoE power from Ethernet link state. The optional PoE HAT has no
software-readable presence or negotiation signal.

Saving a setting is not the same as applying it. Settings read on every use take
effect at once, settings the UI caches when it starts do not. `settings get` and
`settings set` say which of the two a setting is.

Two things about the console distort measurements, so do not take power numbers
from a build that contains it. On the ESP32 boards the console holds an APB
frequency lock for its lifetime, because UART receive drops characters while
automatic light sleep gates the APB clock. On the M5StickS3 no lock is needed,
`CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION` already keeps the chip out of light sleep
while USB is connected.

### Recovering a locked-up M5StickS3

The Watchdog setting is enabled by default. Turn it off in `Settings->Features->Watchdog`
and reboot before attaching a JTAG debugger, because halting the CPU stops the watchdog feed.

If the M5StickS3 is powered off and will not turn on, single click the side button.

If the device is wedged, the screen is dark, and USB is not enumerating, first
try the PMIC-safe uploader below while the application can still answer. USB
unplugging alone is not a PMIC reset: an already-set `DL_LOCK` survives an ESP
reset, a PMIC watchdog reset, and removal of USB power while the battery is
connected. If the lock is already set and the application cannot clear it, the
device needs true PMIC power loss (battery disconnect/depletion or service)
before the side-button recovery can work:

1. Remove battery power or have the battery fully depleted/service-disconnected.
2. Restore battery power, then press and hold the side button for about two seconds.
3. When the green LED inside the device flashes, release the button.
4. Connect USB. The port should enumerate in download mode.
5. Reflash with `pio run -e m5stick-s3 -t upload`.

For a responsive developer-console build, use the PMIC-safe uploader. It
disarms the external watchdog before entering ROM download mode, verifies that
the long-press recovery path is unlocked, and starts PlatformIO only after both
checks pass:

```sh
python3 tools/flash_prepare.py --port /dev/cu.usbmodemXXXX \
  --env m5stick-s3-debug
```

If preflight cannot reach the application, it refuses to flash and prints the
manual recovery steps above. A cancelled preflight should be followed by
`flash cancel` on the console, or by a reboot, so normal watchdog protection is
restored.

## Usage

For a screen by screen tour of the interface with a screenshot of every page,
see the [UI walkthrough](docs/ui-walkthrough.md). For the exhaustive reference
of every setting and every button input mode, see
[settings and controls](docs/settings-and-controls.md).

On physical-button Stick boards, `Settings->Display->Legend` keeps the shipped
Buttons placement by default, moves all three button legends into the Bottom
navigation band, or hides the hints with Off without disabling the buttons.
The choice takes effect after Restart; touch boards omit this
setting because they have no physical-button legends, while the M5Stack Core
keeps its physical button legends in the navigation band. With Buttons
placement the floating right legend reserves its column only for the rows level
with it. Row width and translation update during the scroll; label sizing (including button-label
wrapping) and the full layout settle wait for the gesture to end.

Setting names use the full row width above their switches. Long names wrap,
and the page scrolls as needed. This retains the selected font and complete
wording instead of squeezing names into clipped columns.
Display controls also leave space for their focus outlines between rows.

The top level menu has the following entries, in navigation order:
- `Connect`
- `Scan`
- `Delete`
- `IR`, when the board has an IR LED and Infrared is enabled
- `Settings`
- `Level`, when the IMU is enabled and its sensor is present
- `Off`

On first use, put the target camera into pairing mode, then hit `Scan`. If the
camera advertises a known, matching signature, it should appear in the list.
You can then connect to the target camera, which, if successful, will save the
entry and show the remote menu.

On boards without a touchscreen, the three on-screen button hints are hidden
only while the initial connection progress overlay owns the screen. Canceling
the attempt or dismissing a terminal connection failure returns to Main and
restores those hints. They are display hints only; the physical buttons remain
the input path throughout.

`furble` will identify as `furble-xxxx` where `xxxx` is a consistent identifier enabling one to differentiate multiple controllers.

Upon subsequent use it should be enough to hit `Connect`, selecting the
previously paired device and leading to the remote menu.

From the remote menu you may choose to disconnect, control the shutter or activate the intervalometer.

When a dialog is open, it temporarily owns the physical navigation and shutter
inputs; closing it returns control to the page underneath. Stacked dialogs keep
input with the topmost dialog.

More details are in [Controls](docs/wiki/Controls.md) and [Settings and controls](docs/settings-and-controls.md).

### GPS Location Tagging

Location tagging is supported on the cameras the feature table marks in its GPS
column: Fujifilm, Canon EOS (Smart), Ricoh, PENTAX, Sony ZV and Panasonic
LUMIX. The table is the support statement. Nikon (Smart) implements the same
location write in `lib/furble/NikonSmart.cpp`, and its row has Scanning ticked,
but Pairing, Shutter Release, Focus and GPS are crossed, so it is not a
supported model. Location tagging needs an M5Stack GPS unit on Grove Port A.
The M5Stack units are the AT6668/CASIC family, so one set of $PCAS and NMEA
support covers them all. u-blox receivers are detected by a MON-VER poll and
configured over UBX, Quectel by `$PQTMVERNO` over `$PAIR` and `$PQTM`, and Unicore
by `$PDTINFO` over `$CFG`. All three identification probes go out in one window,
so a receiver that answers none keeps the NMEA path with no extra delay. After
detection furble asks a u-blox receiver which signal bands it implements: an
L1-only M10 refuses the question and stays on L1, while a dual-band F10 answers
and runs both bands of each constellation it enables.

| Unit | Antenna | Status |
| :--- | :--- | :--- |
| [GPS/BDS Unit v1.1 (AT6668)](https://shop.m5stack.com/products/gps-bds-unit-v1-1-at6668) | Ceramic patch | Supported. Indoor reception is marginal. |
| Unit-GPS (SMA) | External SMA antenna | Supported. Recommended for weak or indoor reception. |
| Module GPS v2.1 | SMA | Planned. Not yet in firmware, Core and Core2 only. |
| [Mini GPS/BDS Unit](https://shop.m5stack.com/products/mini-gps-bds-unit) | Ceramic patch | End of life, 9600 baud. |
| u-blox M10 (MAX-M10S, MIA-M10Q, M10 UART modules) | Module dependent | Simulator-tested, hardware-untested. Detected automatically; UBX configuration, NAV-PVT accuracy, power save, software standby and AssistNow Autonomous. |
| u-blox dual-band (NEO-F10N and other F10 UART modules) | Dual-band L1/L5 | Simulator-tested, hardware-untested. L1 and L5 signals of GPS, Galileo, BeiDou and QZSS, no power save mode, no GLONASS. |
| Quectel LC76G, LC29H (module or a breakout of one) | Module dependent | Simulator-tested, hardware-untested. Detected automatically; `$PAIR` and `$PQTM` configuration of rate, sentence set, constellation, SBAS, platform, timed backup mode and save on shutdown. |
| Unicore UC6580 | Module dependent | Simulator-tested, hardware-untested. Detected automatically; `$CFG` configuration of rate, sentence set, constellation, the Portable and Stationary dynamic models, restart and save on shutdown. No standby: UC R1.5 documents none, and furble reports that rather than pretending. |

See [docs/supported-hardware.md](docs/supported-hardware.md) for the full unit
matrix. GPS support can be enabled in `furble` in `Settings->GPS`, the camera
must also be configured to request location data.

The M5Stack Core and the Waveshare ESP32-S3-ETH have no GPS UART. Grove
Port A on the Core is the internal I2C bus that carries the IP5306 and the
MPU6886, so it cannot host a UART, and GPIO13 on the Waveshare is the W5500
SPI clock. Both report the receiver absent, and the GPS setting does not
create one.

Phone GPS fallback. When the wired receiver has no fresh fix and the companion
app is connected with phone GPS enabled, furble uses the phone fix. On iOS,
fixes continue while the app is in the background. On Android, continuous
background delivery still needs a foreground location service. The phone's
reported horizontal accuracy is carried into the fix and the MQTT `accuracy`
field when known; an unknown accuracy is omitted rather than reported as zero.
See [docs/companion.md](docs/companion.md) for the source priority and platform
details.

The default GPS baud is 9600, preserving existing installations. The v1.1
AT6668 unit is expected to use 115200. Select `Auto` to probe 115200, 9600,
38400, 57600, 19200, and 4800, or select a fixed rate under
`Settings->GPS->GPS Baud`. Auto declares a receiver only after two checksummed
NMEA sentences. A fixed baud instead arms a 30-second acquisition deadline.
Either way, if no valid sentence arrives the receiver is reported `absent`, the
external rail is dropped, and furble retries once after 60 seconds. A live
AT6668 lock has not yet been recorded on hardware.

The GPS receiver itself can also be configured under `Settings->GPS`:
- `Update rate` (how often the receiver reports a position, from 1000ms down to 100ms)
- `Sentences` (cut the receiver down to the sentences `furble` actually reads)
- `Constellation` (which satellite systems the receiver listens to)
- `Fix Hold` (keep sending the last fix for up to an hour after the receiver
  loses it, so a tunnel or a doorway does not cost a run of geotags)
- `Extrapolate` (while a fix is held, project it along the last course and
  speed, experimental)
- `Power saving` (always on, PCAS12 standby, or experimental rail cycling)
- `Assisted start` (position/time, with optional cached ephemeris replay)
- `Platform` (portable, stationary, pedestrian, or vehicle dynamic model)

Three more settings apply only to a u-blox M10 receiver and are set from the
serial console or the companion app, not the device menus: `gps_gnss` (the
constellation mask, 0 follows Constellation), `gps_psm` (power save: off,
cyclic tracking or on/off, default off) and `gps_ana` (AssistNow Autonomous,
default off). `gps_gnss` also selects the mask a Quectel or Unicore receiver is
given, and both read `Power saving` and `Platform` too: where the part has no
command for one of them, furble says so instead of sending nothing. On a Quectel
part, `Power saving` needs the 10 or 15 second duty interval, because backup
mode has no setting below 10 seconds and the 5 second interval is refused. An
LC29H or LC79H only takes its dual-band constellation set, GPS with Galileo and
BeiDou, and a Unicore part keeps the L5 band of each constellation it is asked to use.
With Rail cycling, both save their configuration to flash once after it changes
rather than on every duty cycle. furble reads one setting back before it saves
or skips the configuration, so a receiver that rebooted or was swapped is
configured again; a part whose read never matches, or whose saves do not
survive a power cut, stops being read or saved for the session instead of
rebooting or rewriting its flash on every wake.

Run `gps` to see which backend was detected, and `gps text` to see a
Quectel or Unicore receiver's identity, the plan it was given, and how each
command ended. Both are described in
[docs/console-commands.md](docs/console-commands.md#gps).

`Settings->Time` selects the local time zone. The default UTC keeps the previous
camera clock behaviour. The Time page also shows local time with its offset and
plain UTC. Auto (GPS) uses the nearest curated zone from a fresh wired fix; the
manual choice always wins, and Auto falls back to UTC after 30 minutes without a
fresh fix or immediately when a fresh fix is outside the 30-degree nearest-zone
radius. A candidate zone change is held for 5 minutes so a noisy fix cannot
churn the camera clock. Camera clock writes keep UTC as the source of truth;
protocols with a timezone field receive the standard offset and DST flag, and
protocols without one receive the selected or derived local civil time. The GPS
Data page continues to show the receiver's UTC timestamp.

A board without a calendar RTC chip, such as the M5StickS3 or Core, keeps its
running clock across a soft reset: `esp_restart()`, an OTA restart, a panic, a
USB reset and most watchdog resets. `time status` then reports source `rtc`
with `rtc: no`, and the uncertainty grows by an estimate of 100 ppm of the
elapsed time plus one second. The next GPS, NTP or companion sample replaces it.
An RTC watchdog system reset clears the clock and falls back to the saved NVS
value, as a power-on or brownout does. See
[docs/console-commands.md](docs/console-commands.md#time) for the full rules.

Update rate, Sentences, and Constellation default to `Default`, which leaves
those receiver settings alone. Power saving defaults to Always on, Assisted
start is Off, and Platform defaults to Do not send. A change is sent to the
receiver when GPS is enabled, and the receiver goes back to its own defaults
the next time it is powered off.

`Settings->GPS->GPS Data` shows fix age, satellites, speed, coordinates,
altitude, and UTC time. A fix is reported only while the last location is
younger than 30 seconds, so a receiver that stops producing sentences cannot
keep claiming a live fix. `Raw NMEA` shows received sentences, fix/error
counters, binary configuration status, and a Hot restart button. `Satellites`
enables the extra GSV/GSA parser and shows per-satellite C/N0, used flags, and
PDOP/HDOP/VDOP. `gps platform` is intentionally marked hardware-tuning-pending;
the receiver's response and the effect of its dynamic model have not been
verified on an AT6668 unit. `gps monhw` uses the CASIC 2.14.2 field offsets,
including the 32-bit jamming word; the layout and a live decode are confirmed
on the AT6668, while the meaning of the antenna and jam status bits still needs
a qualified antenna comparison. `gps ubx` reports a u-blox M10 receiver; see
[docs/console-commands.md](docs/console-commands.md).

### Intervalometer/Timer

The intervalometer can be configured via three settings in `Settings->Timer`:
- Count (number of images to take)
- Delay (time between images)
- Shutter (time to keep shutter open)
- Deep Sleep and Sleep Threshold (optional, M5StickS3 and M5StickC Plus2 only)

Count can be configured up to 999 or infinite. Deep Sleep powers the remote off
between frames when the next delay is at or above the threshold. The threshold
defaults to 60 seconds and accepts 0 to 999 seconds. After a timed wake, furble
reconnects once and continues the remaining frames. A clock kept across a soft
reset on a board without an RTC chip is not trusted for the resumed wait, so
that wait counts from boot, as it does after an NVS restore. A verified timed
wake is bounded instead: the shutdown predicts the clock at the wake instant
from the interval it arms, keeps the prediction in power-off retained memory,
and adopts it only when the board confirms the wake. Its uncertainty is whatever
the clock carried at shutdown plus two seconds plus two percent of the
powered-off interval, so it grows by that much on every sleep of a run. The
intervalometer's own timing is unaffected while no other source corrects the
clock in between, because its saved deadline and the adopted clock come from the
same prediction; an absolute timestamp does carry the accumulated window, and a
GPS, NTP or companion sample replaces it.
Delay and shutter time can be figured with custom or preset values from 0 to 999 in milliseconds, seconds or minutes.

Some camera protocols such as Ricoh GR trigger capture with a single operation request and do not expose separate exposure start/stop control. For those cameras the intervalometer still controls the wait, count, and delay between captures, but the camera ignores the configured shutter-open duration.

### Bulb

`Bulb` on the connected menu holds the shutter open for a set time, which saves
watching a stopwatch during a long exposure.

Set the length under `Bulb->Duration`, then hit `Start`.
The page counts down and the shutter is released at zero.
The duration is remembered for next time and defaults to 30 seconds.

`Stop` ends the exposure early, and leaving the page also releases the shutter,
so an exposure never keeps running out of sight.

The camera must be in bulb mode, otherwise it will end the exposure on its own
and the countdown will simply run out.

`Bulb` needs a camera that can end a held exposure with a release command. When
the connected session cannot, furble disables the `Bulb` entry rather than
starting a countdown that cannot finish the shot. Ricoh GR bodies are the
current case: their operation request has no stop primitive.

### Shutter Lock

When in `Shutter` remote control, holding focus (button B) then release (button A) will engage shutter lock, holding the shutter open until a button is pressed.

The focus control is enabled only when every connected camera has a half-press
or AF-only command. A session that cannot honour it disables the control:
Ricoh has no focus primitive, LUMIX has no focus opcode, and the Nikon Remote,
Nikon Smart, and DJI classes have no focus command. The capability is the
intersection across a multi-camera session.

### Bluetooth

The Bluetooth options live under `Settings->Bluetooth`.
`TX Power` has moved there from the top level of `Settings`.

`Scan mode` sets how hard the radio listens while `Scan` is looking for
cameras.
`Full` is the default and spots a camera fastest.
`Balanced` and `Low` listen less of the time, which is easier on the battery
but can take longer to find a camera.

`Scan timeout` ends a scan by itself after 30, 60 or 120 seconds.
The default is 60 seconds, so a forgotten `Scan` page stops listening instead of
running until you leave it. `Never` is still available and is kept once chosen.
A scan also stops when the screen sleeps.
When a scan does end on its own, the `Scan` page shows a `Scan finished` notice
with a `Rescan` button.

Pairing with a saved camera uses a reduced connect-scan duty, so neither setting
slows down `Connect`.

### Power

The CPU speed can be selected under `Settings->Power->CPU speed`, with a choice
of 80, 160 or 240 MHz.
The default is 160 MHz, and a change takes effect immediately.

A higher speed makes the interface feel snappier, but it costs battery life.
80 MHz is the gentlest on the battery, 240 MHz is the most demanding.

`Settings->Power->Battery Style` controls what the battery indicator in the
header shows.
`Icon` is the default, `Percent` replaces the icon with the charge level, and
`Both` shows the icon and the level together.

`Settings->Power->Battery` is a page of battery detail, showing the charge
level, the voltage, the current draw where the controller can measure it,
whether it is charging, and an estimate of the remaining runtime.
Rows the controller cannot measure are simply not shown, so the page is shorter
on some boards.

`Settings->Power->Sleep while connected` lets the controller doze between
Bluetooth events while a camera is connected.
It is on by default on a fresh M5StickS3 and off elsewhere, and it is only
offered on the M5StickS3; the other controllers cannot sleep with a connection
up. Existing devices keep their stored choice.

Turning it on is a worthwhile saving on a long shoot.
The trade is that the first press after a quiet spell may take a moment longer
to reach the camera.
The setting is read when a connection is made, so switch it before connecting.

### Display

The window title can be hidden with `Settings->Display->Show Title`.
It is on by default.
Hiding it frees up space in the header for the status icons, which is welcome
on the narrow stick displays.

Fresh devices start with an Inactivity timeout of 60 seconds and Screen off set
to Off. The M5Stack Core holds its IP5306 boost on for the session, so a
panel-off state no longer trips the PMIC's light-load cut. Existing devices keep
their stored choices, so an upgrade does not rewrite a chosen timeout or mode.

### Themes

A few basic themes are included, to change:
* `Settings->Themes-><desired theme>`
   * hit 'Restart' to save and restart for the theme to take effect
   * better dynamic theme change support is improving in upstream LVGL

## Motivation

I found current smartphone apps for basic wireless remote shutter control to be
generally terrible.
Research revealed the main alternative was attaching a dongle to the camera, of
which there were many options varying in price and quality.
I really just wanted the [Canon
BR-E1](https://www.eos-magazine.com/articles/remotes/br-e1-canon-bluetooth-remote.html),
but for my camera.

### Possibly Supported Cameras

#### Fujifilm

Fujifilm has two BLE remote generations. Older bodies use the Basic token
protocol, which is still implemented by `FujifilmBasic`. The July 2025 security
change moved affected bodies to the Secure registration protocol. X100VI 1.30
and later and X-S20 3.30 use Secure: the Basic pairing service `91F1DE68` is
absent from their firmware, so no Basic path is present. A Secure body advertises the bare model plus a
five byte serial and uses service `A9D2B304` before registration and
`123D8F06` afterwards. Reports of further confirmed Fujifilm cameras are
welcome. X100T and earlier fixed-lens bodies are Wi-Fi only, not BLE remote
targets. See the [camera protocol research](docs/camera-research/fuji-canon-nikon.md).

#### Canon

With access to a Canon EOS M6, I was able to implement support for it. Other
Canon cameras might work, but I suspect the shutter control protocol will be
different.
@wolcano kindly implemented initial support for the Canon EOS RP.
@hijae kindly helped with better Canon EOS R support.

#### Ricoh

Ricoh GR IV and GR IV HDF firmware 1.20 are supported. This support was
graciously implemented by @sky18Dragon. GR III and GR IIIx carry the same BLE
service UUIDs but are not certified because their power and WLAN behaviour
differs from GR IV. GR II is Wi-Fi only and is not a BLE remote camera.
Focus-only controls are intentionally unsupported. The documented Ricoh Focus
Mode setting does not trigger autofocus, and no separate half-press command has
been verified. The BLE `OperationRequest` `{0x01, 0x01}` sequence is a capture
request with autofocus, not a focus-only command. Location tagging enables the
Camera Service GEO Tag characteristic and sends the shared 32-byte GPS
Information packet with the WGS84 datum selector. A shutter press never writes
to a body that reports `BLE_STARTUP`: the fresh `OperationMode` read decides,
and a standby body gets one bounded reconnect wake attempt first, described in
the [camera remote protocols](docs/protocols/camera-remotes.md#ricoh-standby-gate-and-wake)
page. See the [Ricoh BLE protocol
reference](https://github.com/dm-zharov/ricoh-gr-bluetooth-api) and the
[camera protocol research](docs/camera-research/ricoh.md).

#### Nikon

Nikon cameras that support the remote wireless controller (ML-L7) should work,
use the "Connection to remote" menu option.
This has been tested on a Nikon COOLPIX B600. Unfortunately, the remote wireless
mode has no support for GPS or focus functions, thus only shutter release works.
Note that other Nikon cameras will appear in the scan, but will not pair
(further support is under investigation).
@herrfrei kindly assisted with Z6 III support.

#### Sony

Sony cameras appear to use a reasonably uniform and robust bluetooth control
protocol. Most modern Sony cameras should be supported. Testing was performed
on Sony ZV-1F.

Two advertisement generations are recognised. A 2019 body such as the
ILCE-7RM4 advertises tag 0x22 with bit 1 clear (`0xE8` or `0xEC`); the 2020 and
later bodies set it. Both reach the camera list, and the generation only decides
which location handshake is used.

The location packet is 91 or 95 bytes in a single ATT write, so the link needs a
98-byte MTU. furble asks for 158 before connecting and checks what the body
answered. A 2019 body exposes neither `DD30` (allow) nor `DD31` (enable), so the
DD11 packet is written directly; if the body refuses it or the link cannot carry
it, the location is silently skipped for that session and the shutter keeps
working.

To pair with a Sony camera (some models may have different menu options, the
following matches the ZV-1F):
- set 'Bluetooth Rmt Ctrl' to 'On'
- set 'Bluetooth Function' 'On'
- under Bluetooth, start 'Pairing'
- start 'Scan' with `furble'
   - due to an oddity with the Bluetooth library, if `furble` 'Scan' is started
     first, the Sony camera may not appear

#### Protocol Reverse Engineering

Android supports snooping bluetooth traffic so it was trivial to grab a HCI log
to see what the manufacturer supplied camera app was doing.

For all supported cameras, a snoop log of:
- scanning
- pairing
- re-pairing
- shutter release

was analysed with Wireshark.

It was then an experiment in reducing the interaction to the bare minimum just
to trigger the shutter release.

### Supporting More Cameras

The best way is to repeat the previous steps, analyse the bluetooth HCI snoop
log with Wireshark, implement, then test against the actual device.

## Background Story

### Requirements

#### Hardware

I wanted a complete solution out of the box to have:
- bluetooth low energy
- physical button
- visual indicator (LED or display)
- battery
- case
- low cost

My search concluded with the [M5StickC](https://m5stack.com/products/stick-c)
from [M5Stack](https://m5stack.com).
The M5StickC was later replaced by the M5StickC Plus and then the M5StickC
Plus2, and the M5StickC and Plus2 are now end of life. The M5StickS3 is the
current Stick board furble supports; see Supported Controllers.

The M5StickC is an ESP32 based mini-IoT development kit which covered all of the
requirements (and more). At time of writing, M5Stack sell the M5StickC for
US$9.95.
The M5StickC Plus and Plus2 later sold for US$19.95.

#### Software

The project is built with [PlatformIO](https://platformio.org) and depends on
the following libraries:
- [esp-nimble-cpp](https://github.com/h2zero/esp-nimble-cpp)
- [LVGL](https://github.com/lvgl/lvgl)
- [M5Unified](https://github.com/m5stack/M5Unified)
- [TinyGPSPlus](https://github.com/mikalhart/TinyGPSPlus)

# Known Issues

- depending on your perspective, battery life is anywhere from reasonable to bad
   - with an active BLE connection and power management, the ESP32 consumes around 30mA
      - an M5StickC Plus2 would last around 6 hours
      - an M5StickC Plus would last around 4 hours
      - an old M5StickC would last around 3 hours
   - if battery life is crucial, and form factor is not, consider an M5Stack Core with the 1500mAh module
      - this might last 50 hours

# Things To Do

- Support more camera makes and models
   - Get access to and support the following:
     - Nikon Z
     - Others?

# Links

Inspiration, references and related information for this project came from the following projects/posts:
- Canon
   - https://iandouglasscott.com/2017/09/04/reverse-engineering-the-canon-t7i-s-bluetooth-work-in-progress/
   - https://github.com/ArthurFDLR/BR-M5
   - https://github.com/RReverser/eos-remote-web
- Fujifilm
  - https://github.com/hkr/fuji-cam-wifi-tool
  - https://github.com/petabyt/fudge
- Ricoh
  - https://github.com/dm-zharov/ricoh-gr-bluetooth-api
- Sony
   - https://gethypoxic.com/blogs/technical/sony-camera-ble-control-protocol-di-remote-control
   - https://gregleeds.com/reverse-engineering-sony-camera-bluetooth
   - https://github.com/Staacks/alpharemote
