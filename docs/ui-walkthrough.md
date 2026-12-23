# furble UI walkthrough

This is a screen by screen, screenshot-based tour of the furble interface. Every
screenshot is a deterministic render from the SDL host simulator over a modeled
panel, never a photograph of physical hardware. The primary detail set is the
M5StickS3 (135x240) panel in the Default theme; the same UI is also captured on
the M5StickC (80x160), M5Stack Core (320x240), LilyGO T-Deck (320x240), LilyGO
T-Watch Ultra (410x502) and LilyGO T-Beam Supreme (128x64). The T-Deck,
T-Watch Ultra and T-Beam Supreme have not run on a device; their screenshots
show the shared UI code with synthetic fixtures, not hardware verification.

This document shows what each page looks like, what the elements do and how you
reach them. For the exhaustive per setting tables (default, values, when a
change applies, board gating), see the companion reference:
[settings and controls](settings-and-controls.md). For the screenshot-driven
layout and contrast review, including every implemented fix and the open
limitations, see the [UI screenshot audit](ui/UI_AUDIT.md).

## How to read this tour

- Screenshots are the M5StickS3 135x240 board class, default theme, unless a
  section says otherwise. The board-by-board galleries and complete page sets
  are in [Panels and themes](#panels-and-themes); the directory layout is
  described there.
- "Focus" is the highlighted item. The filled accent bar (dark blue in Default
  and Dark, dark orange in Mono Furble) or the focus outline marks it. All three
  themes keep focused text and icons at or above a 4.5:1 contrast ratio against
  the filled row; see the [UI screenshot audit](ui/UI_AUDIT.md).
- Navigation is described with the three logical inputs: previous, select, next.
  See [Controls](#controls) for how those map to real controls on each board.
- Some settings pages are longer than the screen and scroll. For those the tour
  shows the top of the page and then a strip of the lower rows, so every option
  is pictured. Narrower boards show fewer rows per screen, so the same page takes
  more scrolling there. The 128x64 T-Beam Supreme shows two to three rows at a
  time and scrolls every long list.
- Some row labels wrap onto a second line and a few long roller options or page
  titles are clipped on the 135 px panel. The text beside each picture gives the
  full option list, and [settings and controls](settings-and-controls.md) gives
  each value's default and when it applies.
- Screenshots are captured with the optional-hardware simulator flags enabled
  (`FURBLE_SIM_IR`, `FURBLE_SIM_FEEDBACK`, `FURBLE_SIM_SD`), so IR, Feedback and
  Storage pages are pictured on every modeled panel. Those flags report
  capabilities in the simulator; they do not add hardware to a board. Pages
  gated by a missing board feature or a missing receiver are noted in the
  coverage matrix.
- All screenshots are losslessly recompressed PNGs. The committed files are
  small, but they decode to the same pixels the simulator wrote.

## Controls

furble drives the whole interface with three logical inputs. They map to real
controls per board.

| Board family | Previous / Back | Select / Shutter | Next / Focus |
| :--- | :--- | :--- | :--- |
| M5StickC, StickC Plus | Power (PEK) button | BtnA (front) | BtnB (top) |
| M5StickC Plus2, StickS3 | Side power button | BtnA (front) | BtnB (top) |
| M5Stack Core, Core2, Tough | BtnA (left) | BtnB (middle) | BtnC (right) |
| LilyGO T-Deck, T-Deck Plus | Keyboard Backspace, trackball left/up step | Keyboard Enter, trackball click | Trackball right/down step |
| LilyGO T-Watch Ultra | Power key click (wraps), hold 0.8 s for Back | BOOT button | Not fitted; the previous key wraps to every row |
| LilyGO T-Beam Supreme | BOOT button; hold for Back | Power key | Not fitted; the previous key wraps to every row |

The LilyGO rows are two-control or trackball/keyboard hardware, not three-button
M5 panels. The T-Beam Supreme image compiles the two-control input tier, so one
direction wraps and there is no third key to move focus forward. The physical
T-Deck/T-Beam/T-Watch have not been used as a benchmark; see
[supported hardware](supported-hardware.md).

Two-button navigation is the default and only navigation model:

- Previous (left) moves focus to the previous item. A long press, about 0.8 s,
  is Back from anywhere. On the shutter page a short press is also Back.
- Select (middle) activates the focused item. On the shutter page it fires the
  shutter.
- Next (right) moves focus to the next item. On the shutter page it holds focus.

One-button mode is a shipped, opt-in alternative that changes only the shutter
page. Set it under `Settings` > `Features` > `Button Mode`. The full input model,
including the one-button gestures and shutter lock, is documented in
[Part 2 of the settings and controls reference](settings-and-controls.md#part-2-button-input-and-controls).

## Boot

![Boot splash](img/boot-splash.png)

On power up furble draws a boot splash with a progress bar while it brings up
each subsystem (Infrared, Feedback, Storage, Power, Bluetooth, Companion). The
splash is the shipped default and can be turned off under
`Settings` > `Features` > `Boot screen`. The splash is drawn directly to the
display before the LVGL interface takes over. The simulator snapshots it during
boot through a dedicated capture hook, before the main menu replaces it.

## Main menu

![Main menu](img/main.png)

The main menu is the home screen. Its entries in order are:

- **Connect**: connect to a saved camera.
- **Scan**: search for a new camera to pair.
- **Delete**: remove a saved camera.
- **IR**: fire the camera over infrared. This entry appears only when the board
  has an IR LED and Infrared is enabled.
- **Settings**: the settings tree, described below.
- **Level**: the spirit level, shown when the IMU is enabled and its sensor is
  present.
- **Off**: power the device off.

The header shows the connection state and the battery indicator. With no saved
camera the Connect and Delete rows are disabled rather than dropping into an
empty list, and the main menu scrolls on the smallest panels:

![Main menu with no saved camera](img/states/main-no-saved-camera.png)

### Connect, Scan, Delete

These three entries open list pages driven by live Bluetooth activity. The
simulator seeds a saved camera and a fake scan, so each list renders with an
entry:

![Connect list](img/connect-list.png)
![Scan list](img/scan-list.png)
![Delete list](img/delete-list.png)

- **Connect** lists your saved cameras. Selecting one connects to it. With
  Multi-Connect enabled the list also carries a Multi-Connect action to bring up
  more than one camera.
- **Scan** searches for nearby cameras in pairing mode and shows them as they
  are found, with a scanning indicator. Selecting a found camera pairs and
  connects to it.
- **Delete** lists saved cameras so you can remove one.

A finite scan ends with a `Scan finished` notice and a `Rescan` button. Pairing
a camera that is already saved is refused with an `Already saved` dialog rather
than starting a second link:

![Scan finished](img/states/scan-finished.png)
![Already saved dialog](img/states/already-saved.png)

The connecting overlay they lead to is shown next.

### IR

![IR page](img/ir.png)

The IR entry opens a page with a single Fire button. Selecting it fires the
shutter over the IR LED using the protocol set under `Settings` > `Infrared`. The
entry exists only when the board reports an IR LED and that setting is on; the
simulator reports one behind `FURBLE_SIM_IR`, so the picture is the with-LED
render. The Connected menu carries the same page as **IR**.

## Connecting

![Connecting overlay](img/connecting.png)

When you connect, furble shows a progress overlay naming the camera with a
Cancel button. Selecting Cancel aborts the attempt and returns to the menu. When
the link comes up the device moves to the Connected page. A failed initial
connection puts up a readable error dialog whose OK button owns the focus, so
the physical buttons can always dismiss it:

![Connect failed dialog](img/states/connect-failed-notouch.png)

On physical-button
boards, the three on-screen button hints are hidden while this initial overlay
is active and restored when Cancel returns to Main. A terminal connection
failure follows the same return path after its error is dismissed.

### Camera pairing code

![Camera pairing code](img/camera-pairing.png)

Some cameras request numeric-comparison pairing. furble shows the six-digit code
the camera generated in a modal before authorizing the link. Compare both
displays, then select **Confirm** only when they match. **Cancel** rejects the
request and drops the link. On the 80x160 M5StickC the two actions read **Yes**
and **No**, because the wider labels do not fit that panel.

A passkey-display request is the other direction: the code is furble's own
pairing passkey, which you type on the camera, and the modal offers Cancel only.
That passkey is fixed for the build, so a display request carries no
man-in-the-middle protection; the numeric comparison above does.

A prompt is answerable for 30 seconds, matching the Bluetooth Security Manager
timeout. After that it rejects itself and the connect fails, because an answer
the stack has already abandoned cannot complete the pairing. The screenshot is a
deterministic simulator render of the production modal; the real BLE exchange
still requires a camera that supports numeric comparison.

## Connected

![Connected menu](img/connected.png)

Once a camera is connected furble shows the Connected menu. Its entries in order
are:

- **Remote**: the shutter control page.
- **IR**: fire the shutter over infrared. Shown only when Infrared is supported
  and enabled.
- **Bulb**: a timed long exposure.
- **Interval**: the intervalometer, sharing the Timer configuration.
- **GPS Data**: the live GPS page.
- **Disconnect**: drop the camera and return to the main menu.

When the IMU setting is enabled, Connected also contains **Level**, a live
spirit-level view. Settings > Diagnostics contains **IMU**, which shows the
accelerometer sample and gyro state. Both pages use the physical sensor on
firmware and the deterministic IMU seam in the simulator.

### Remote

![Remote shutter page](img/remote.png)

The Remote page is the shutter control. Select fires the shutter, Next
half-presses focus. Hold focus then press the shutter to lock the shutter open
for a long exposure. Leaving the page always releases the shutter. On Ricoh,
the Focus control remains visible in the generic UI but is a no-op: the BLE
protocol has no verified focus-only operation. The Ricoh shutter performs
capture with autofocus. On touch boards the on-screen Shutter, Focus, and
Shutter Lock buttons are always visible; the screenshot shows the button-board
indicators. A per-camera hide/disable treatment remains a UI follow-up.

### Cameras

![Cameras page](img/cameras.png)

Cameras lists every camera in the session's target set with its live status, so
one picture covers single and multi-connect: each row is the camera name and one
of `connected`, `reconnecting`, `reconnecting <n>%`, `lost`, `disconnecting` or
`idle`. The list rebuilds once a second while the page is open and the session is
active. With Multi-Connect off it holds the one camera; with it on, the Connect
page lists a checkbox per saved camera and every camera you connect gets a row
here.

### Bulb

![Bulb page](img/bulb-menu.png)

Bulb is a timed long exposure. The page carries the Duration row, a hint that the
camera must be in its own bulb (B) mode, and Start.

![Bulb duration page](img/bulb.png)

The Duration row opens the spinner: the value, then the unit (milliseconds,
seconds, or minutes). The chosen duration is remembered for next time, and the
row reads the full unit back as `30 secs`.

Start opens the run page and holds the shutter for the chosen duration:

![Bulb run page](img/bulb-run.png)

The run page counts the exposure down and Stop releases the shutter early and
returns to the duration page. When the timer reaches zero the state reads
`Done (<elapsed>)` and the button becomes Restart. A camera class with no way to
end a held exposure cannot start one: the run is refused, and the Connected
menu's Bulb row is disabled for that camera.

### Interval

Interval opens the same page as `Settings` > `Timer`, described under
[Timer](#timer). It runs the intervalometer with the stored Count, Delay,
Shutter, and Wait values. Press Start to run and Stop to end early.

![Intervalometer run page](img/timer-run.png)

The run page shows the state, the frame counter and the remaining time. The state
is `WAIT` during the initial delay, `SHUTTER` while the shutter is held, `DELAY`
between frames, `FINISHED` at the end of a counted run, and `IDLE` after Stop.
The counter reads `<shot>/<count>` for a counted run and a plain total for an
Infinite count, and Stop releases the shutter and returns to the Timer page.

### GPS Data

![GPS data page](img/gps-data.png)

The GPS Data page shows the live fix: age, satellite count, speed, latitude and
longitude, altitude, and UTC date and time. It is reachable both here and under
`Settings` > `GPS` > `GPS Data`.

Below the fix, two smaller rows report the receiver itself, so a receiver that
is alive but not fixing reads differently from one that has gone quiet:

| Row | Reads |
| :--- | :--- |
| `uart nmea 3s` | Where the fix came from (`uart`, `comp` for a companion phone, or `none`), and how long ago the receiver last sent a sentence. `nmea n/a` means nothing has arrived yet. The age switches to whole minutes past 99 s and stops at `99m+`, so the row keeps its width however long a receiver stays quiet. |
| `waiting` | The receiver power cycle state: `disabled`, `acquiring`, `measuring`, `burst`, `waiting`, `standby`, `rail_off`, `resync` or `degraded`. A degraded cycle appends its retry count, as `degraded x1`. |

The console prints the whole receiver state, not this two row summary. `gps
status` adds the fix source, power cycle state, power policy, standby interval,
configured fix interval, sentence age in milliseconds, and the assisted start
mode and cache state.

The rows are short on purpose. On the Stick boards the right hand navigation
indicator floats over the bottom of the page, and a wider row would run
underneath it. For the same reason the date and time share one row here, as they
already did on the 320x240 Core.

The 80x160 M5StickC does not show these rows. That panel has no room left on the
page, and the page carries no focusable control for the buttons to scroll it
with, so the rows would render below the fold with no way to reach them. Raw
NMEA carries the HDOP, degraded state, and receiver counters on that board.

Without a valid position fix the numeric rows use explicit placeholders rather
than TinyGPSPlus defaults: `no fix` for the age, `-- km/h`, `--°` for the
coordinates, `-- m` for altitude and `--` for the date and time. `0 satellites`
and the receiver detail rows still show what the receiver is doing, so a board
with no GPS UART (the M5Stack Core) and a cold receiver both read as idle rather
than as a year-2000 coordinate. The Core capture shows that state:

![GPS Data with no fix on the 320x240 Core](img/core/pages/gps-data.png)

### Satellites

![GPS satellite detail page](img/gps-satellites.png)

The Satellites page enables GSV/GSA capture only while it is open. It reports
the fix type, in-view and used counts, PDOP/HDOP/VDOP, and each satellite's
constellation, PRN, C/N0, and used-in-fix marker. The screenshot uses the
simulator's fixed eight-satellite fixture; it is a deterministic UI capture,
not evidence that the attached AT6668 receiver has been hardware-verified.

## Settings

![Settings root](img/settings.png)

The Settings menu groups every option. Its entries in order are Display,
Features, Infrared, Sensors, GPS, Time, Timer, Theme, Text size, Bluetooth,
About, Power, Feedback, Diagnostics, Storage. Infrared, Feedback, and Storage
appear only on boards with the matching hardware.

The list is longer than the screen. The image above is the top; scrolling down
reveals the rest:

| | |
| :--- | :--- |
| ![](img/scroll/default/settings-2.png) | ![](img/scroll/default/settings-3.png) |

### Display

![Display settings](img/settings-display.png)

Scroll down to reach Screen off and Show Title:

![Display settings, bottom](img/settings-display-bottom.png)

- **Brightness**: screen brightness slider with a live preview.
- **Inactivity timeout**: dim then sleep the screen after an idle period.
- **Screen off**: what the inactivity timeout does (Dim, Off, Off with the
  remote still active on button boards, or Dim then off: dim at the timeout,
  sleep 30 seconds later). Touch boards offer Dim, Off, and Dim then off.
- **Calibrate**: touch calibration. Touch boards only.
- **Show Title**: show or hide the window title in the header.
- **Legend**: on physical-button Stick boards, keep the shipped Buttons
  placement, move all three legends into the Bottom navigation band, or use
  Off to hide the hints without disabling the physical buttons. The
  choice is applied after Restart. Touch boards omit this setting because
  they have no physical-button legends; the M5Stack Core keeps its physical
  button legends in the navigation band.

![Legend setting](img/settings-legend.png)

### Features

![Features settings](img/settings-features.png)

Button Mode picks two-button or one-button shutter control, with a gesture hint
below the roller. The switches below it are Auto-Connect, FauxNY (a fake test
camera for development), Infinite-ReConnect, Reconnect Backoff, Multi-Connect,
Companion (the companion BLE service), Watchdog (M5StickS3 only), Preset Picker
(the exposure preset stepper on the shutter page), and Boot screen (the startup
splash).

Features is the longest settings page. The image above is the top; these frames
scroll down through every switch:

| | | |
| :--- | :--- | :--- |
| ![](img/scroll/default/features-2.png) | ![](img/scroll/default/features-3.png) | ![](img/scroll/default/features-4.png) |

### Companion pairing

![Companion pairing](img/companion-pairing.png)

With the Companion service enabled, a companion app that connects raises a
pairing dialog showing the six-digit code with Yes and No buttons. Confirm that
the code matches the Mac or phone, then choose Yes; No rejects the pairing. The
dialog is width-capped to the Stick panel so the title, code and buttons stay
fully visible. The simulator injects a pending pairing so the dialog renders
without a companion peer.

### Infrared

![Infrared settings](img/settings-infrared.png)

The Infrared submenu holds the Infrared on/off switch and the IR Protocol roller
(Nikon, Sony, Canon, Canon 2s). The whole submenu is hidden unless the board has
an IR LED. The simulator reports an IR LED present (behind a capture flag) so the
submenu renders; see the
[settings reference](settings-and-controls.md#infrared) for the values.

### GPS

![GPS settings](img/settings-gps.png)

The GPS switch is the master control. When it is on, the receiver configuration
rows appear: GPS Baud (Auto, 9600, or 115200), Update rate, Sentences,
Constellation, Power saving, Assisted start, Motion Adaptive, Fix Hold,
Extrapolate, Platform, and the three live pages GPS Data, Raw NMEA, and
Satellites. When GPS is off, only the switch is shown. Extrapolate is greyed
out until Fix Hold is set, because it has nothing to project without a held fix.

With GPS on the list runs past the screen. Scrolling down shows the lower rows:

| |
| :--- |
| ![](img/scroll/default/gps-2.png) |

Each receiver row opens its own page. The option lists, in the order the GPS page
shows them:

- **GPS Baud**: Auto, 9600, 115200.
- **Update rate**: Default, 1000 ms, 500 ms, 200 ms, 100 ms.
- **Sentences**: Default, RMC+GGA.
- **Constellation**: Default, GPS, BDS, GPS+BDS, GLONASS, GPS+GLO, BDS+GLO, All.
- **Power saving**: two rollers, Receiver (Always on, Standby (PCAS12), Rail
  cycling) and Sleep between fixes (No standby, 5 s, 10 s, 15 s).
- **Assisted start**: Off, Position and time, Position, time and ephemeris.
- **Fix Hold**: Off, 30 s, 2 min, 10 min, 60 min.
- **Platform**: Do not send, Portable, Stationary, Pedestrian, Vehicle.

| | |
| :--- | :--- |
| ![GPS Baud page](img/gps-baud.png) | ![Update rate page](img/gps-rate.png) |
| ![Sentences page](img/gps-sentences.png) | ![Constellation page](img/gps-constellation.png) |
| ![Power saving page](img/gps-power.png) | ![Assisted start page](img/gps-assist.png) |
| ![Fix Hold page](img/gps-hold.png) | ![Platform page](img/gps-platform.png) |

Motion Adaptive and Extrapolate are switches on the GPS page itself, so they have
no page of their own.

![Raw NMEA page](img/gps-nmea.png)

Raw NMEA shows the sentences arriving from the receiver, the fix state, and error
counters, binary configuration status, and a Hot restart button. When the
receiver cannot take a setting, the configuration block ends with a `refused:`
row naming it, so a Quectel, Unicore or u-blox part that refused the rate, the
constellation, the platform or standby says so on the device rather than only in
the log. Auto baud probing requires two checksummed NMEA sentences; an
unsuccessful probe marks the receiver absent and cuts the external rail before
one delayed retry. Auto detection has simulator coverage and is pending live
AT6668 verification.

### Time

![Time settings](img/settings-time.png)

The Time page holds the Time zone roller and live clock rows. Local shows the
selected zone's civil time with its current offset. UTC shows the same instant
without an offset. The heading names the effective zone and its source
(`manual`, `gps`, or `utc`). Auto (GPS) picks the nearest curated zone from a
fresh wired fix; the manual choice wins, and Auto falls back to UTC after 30
minutes without a fix or immediately when a fresh fix is outside the 30-degree
nearest-zone radius. UTC is the default so a camera that used UTC before this
setting existed keeps the same clock.

### Timer

![Timer settings](img/settings-timer.png)

The Timer submenu is the intervalometer configuration. Count is the number of
frames, Delay is the time between frames, Shutter is how long the shutter is held
per frame, and Wait is the initial delay before the first frame. A Start button
runs the sequence.

Each row opens its own page. Count carries the Infinite switch plus three digit
rollers; Delay, Shutter and Wait carry the digits and a unit roller (ms, s, min).
Infinite counts frames until Stop instead of stopping at the set count.

A value of 0 means now. Wait 0 starts the first frame immediately, Shutter 0
releases on the next screen update, and Delay 0 starts the next frame as soon as
the release has gone out. Shutter is also the exposure in bulb on a body that
latches the remote press, and on a body in continuous drive it sets how long the
burst runs.

| | |
| :--- | :--- |
| ![Count page](img/timer-count.png) | ![Delay page](img/timer-delay.png) |
| ![Shutter page](img/timer-shutter.png) | ![Wait page](img/timer-wait.png) |

### Theme

![Theme settings](img/settings-theme.png)

Pick Dark, Default, or Mono Furble, then press the Restart button to save and
apply.

### Text size

![Text size settings](img/settings-text-size.png)

Pick Small, Normal, or Large, then press Restart to apply. The setting swaps the
UI font, so menu rows, label:value pages, and the connected view all grow or
shrink together. The gallery below shows the same three pages at each size on the
M5StickS3 (135x240) Default theme.

| Small | Normal | Large |
| :--- | :--- | :--- |
| ![](img/textsize/small/settings.png) | ![](img/textsize/normal/settings.png) | ![](img/textsize/large/settings.png) |
| ![](img/textsize/small/device-info.png) | ![](img/textsize/normal/device-info.png) | ![](img/textsize/large/device-info.png) |
| ![](img/textsize/small/connected.png) | ![](img/textsize/normal/connected.png) | ![](img/textsize/large/connected.png) |

### Bluetooth

![Bluetooth settings](img/settings-bluetooth.png)

- **TX Power**: a submenu with an Adaptive switch and a transmit-power slider
  (P3, P6, P9).
- **Connection power save**: power save on the active connection.
- **Scan mode**: how hard the radio listens during Scan (Full, Balanced, Low).
- **Scan timeout**: end a scan by itself after a chosen time.

TX Power opens its own page with the Adaptive switch and the three step
transmit-power slider:

![TX Power submenu](img/tx-power.png)

The slider's three positions are P3, P6 and P9, described in
[settings and controls](settings-and-controls.md#bluetooth).

The Bluetooth list runs slightly past the screen. Scrolling down shows the last row:

| |
| :--- |
| ![](img/scroll/default/bluetooth-2.png) |

### About

![About page](img/settings-about.png)

A read-only page: firmware version, device ID, build date, IDF version, uptime,
free heap, and reset reason. It scrolls; these frames show the lower rows:

Development firmware shows `dev+g<revision>` and appends `.dirty` for a dirty
checkout. Explicit release versions are shown unchanged.

| | |
| :--- | :--- |
| ![](img/scroll/default/about-2.png) | ![](img/scroll/default/about-3.png) |

### Power

![Power settings](img/settings-power.png)

- **Sleep while connected**: doze between BLE events while connected. M5StickS3
  only.
- **CPU speed**: 80, 160, or 240 MHz.
- **Battery Style**: what the header battery indicator shows (Icon, Percent,
  Both).
- **Auto off**: power off after an idle period. Not on M5Stack Core Basic.
- **Low battery**: what to do on low battery. Not on M5Stack Core Basic.
- **Battery**: a live battery detail page (below).

Power is a long page. The image above is the top; these frames scroll down
through the rest of the rows to the Battery entry:

| | | | |
| :--- | :--- | :--- | :--- |
| ![](img/scroll/default/power-2.png) | ![](img/scroll/default/power-3.png) | ![](img/scroll/default/power-4.png) | ![](img/scroll/default/power-5.png) |

![Battery page](img/battery.png)

The Battery page shows charge level, voltage, current, charging state, and a
runtime estimate. Rows the board cannot measure are hidden.

### Feedback

![Feedback settings](img/settings-feedback.png)

The Feedback submenu picks an Output (Off, Sound, Light, Vibrate, or a
combination, filtered to what the board supports), a per-event mask (Shutter
fired, Countdown, Connect and disconnect, Low battery), and a Volume slider when
the chosen output includes sound. The submenu is skipped on boards with no output
beyond Off. The simulator reports the full output set (behind a capture flag) so
the submenu renders; see the [settings reference](settings-and-controls.md#feedback).

![Feedback events](img/feedback-events.png)
![Feedback volume](img/feedback-volume.png)

The events page carries one switch per mask bit: Shutter fired, Countdown,
Connect and disconnect, and Low battery. The Volume page only exists while the
chosen output includes sound, so its picture comes from a separate capture pass
that seeds Sound (`sim/scripts/docs-screenshots-volume.txt`); the Feedback page
above keeps the shipped Off default.

### Diagnostics

![Diagnostics menu](img/settings-diagnostics.png)

Diagnostics groups read-only status pages.

![Device info](img/diag-device-info.png)
![Power state](img/diag-power-state.png)
![BLE status](img/diag-ble.png)

- **Device info**: chip, cores, flash, heap, uptime, reset reason.
- **Battery**: the same page linked from Power.
- **Power state**: clock frequency, sleep, power-lock rows, tickless idle, and a
  Dump locks button.
- **BLE**: a live BLE status row.

The `Heap: <free> B, min <minimum> B` row on Device info, and the same row on
About, come from the modelled allocator, so they describe the binary that drew
the picture: two runs of one binary print the same figures and a binary built
from a different revision does not. The `diag-device-info`,
`scroll/*/about-{2,3}` and `textsize/*/device-info` frames are pictures of one
build, not fixed values. The UI screenshots workflow therefore never compares a fresh
render with the committed bytes; its only image comparison is the committed GPS
satellite pair against its wiki mirror.

### Sensors

The Sensors page contains the **IMU** switch. It is off by default and requires
Restart after changing it. When enabled, the Connected menu exposes **Level**;
the live accelerometer page is also available under Diagnostics. The page also
holds the **Gestures** entry.

Gestures contains the **Wake Gesture** roller (Off, Tap, Shake, Both), the
**Double-Tap Shutter** switch, and the false-trigger warning. A wake gesture
restores the display from dim or off. The shutter option fires one debounced
shutter command, and only on an active Connected or Remote page: it is blocked
while disconnected, on any other page, and during an intervalometer run. Every
gesture control is disabled whenever the IMU is unavailable, and the 50 Hz
detector only runs while one of the two is enabled.

Deterministic scenarios cover this. `imu-gesture-detect.txt` and
`imu-gesture-doubletap.txt` drive tap, double-tap, shake, walking and
table-bump patterns through the same accelerometer seam the firmware reads.
`imu-gesture-wake-tap.txt`, `-wake-shake.txt` and `-wake-off.txt` drive the
real display-off path. `imu-gesture-shutter.txt` and `-shutter-blocked.txt`
cover the shutter and each guard that blocks it. `imu-gesture-gating.txt` runs
on all three panel widths and checks that every control disables when the
sensor disappears.

![Sensors settings](img/settings-sensors.png)
![Gestures settings](img/settings-gestures.png)

### Storage

![Storage settings](img/settings-storage.png)

The Storage submenu holds GPX Logging on/off, a GPX Interval roller, Export and
Import Settings actions, and a Card Info page. It appears only on boards with a
supported SD card slot. The simulator reports a mounted card (behind a capture
flag) so the submenu renders; see the
[settings reference](settings-and-controls.md#storage).

The submenu scrolls; these frames show the lower rows:

| | |
| :--- | :--- |
| ![](img/scroll/default/storage-2.png) | ![](img/scroll/default/storage-3.png) |

## Dark theme

The Dark theme swaps the light background for a dark one and marks focus with a
green outline. Set it under `Settings` > `Theme` > `Dark` and press Restart.

![Dark main menu](img/dark-main.png)
![Dark connect list](img/dark-connect-list.png)
![Dark scan list](img/dark-scan-list.png)
![Dark settings](img/dark-settings.png)
![Dark features](img/dark-features.png)
![Dark Infrared](img/dark-infrared.png)
![Dark GPS settings](img/dark-settings-gps.png)
![Dark GPS satellites](img/dark-gps-satellites.png)
![Dark Bluetooth](img/dark-bluetooth.png)
![Dark Feedback](img/dark-feedback.png)
![Dark Storage](img/dark-storage.png)
![Dark connected menu](img/dark-connected.png)
![Dark remote page](img/dark-remote.png)

The same long settings pages scroll in the Dark theme. Each strip below runs from
just below the top of the page down to its last row:

Settings root:

| | |
| :--- | :--- |
| ![](img/scroll/dark/settings-2.png) | ![](img/scroll/dark/settings-3.png) |

Features:

| | | |
| :--- | :--- | :--- |
| ![](img/scroll/dark/features-2.png) | ![](img/scroll/dark/features-3.png) | ![](img/scroll/dark/features-4.png) |

GPS and Bluetooth:

| | |
| :--- | :--- |
| ![](img/scroll/dark/gps-2.png) | ![](img/scroll/dark/bluetooth-2.png) |

About:

| | |
| :--- | :--- |
| ![](img/scroll/dark/about-2.png) | ![](img/scroll/dark/about-3.png) |

Power:

| | | | |
| :--- | :--- | :--- | :--- |
| ![](img/scroll/dark/power-2.png) | ![](img/scroll/dark/power-3.png) | ![](img/scroll/dark/power-4.png) | ![](img/scroll/dark/power-5.png) |

Storage:

| | |
| :--- | :--- |
| ![](img/scroll/dark/storage-2.png) | ![](img/scroll/dark/storage-3.png) |

## Panels and themes

furble ships three themes (Default, Dark, Mono Furble) and the simulator builds
six panel models at their native geometry: M5StickS3 135x240, M5StickC 80x160,
M5Stack Core 320x240, LilyGO T-Deck 320x240, LilyGO T-Watch Ultra 410x502 and
LilyGO T-Beam Supreme 128x64. Every image is a simulator render in the
physical-button layout (`FURBLE_SIM_NO_TOUCH=1`); Core2 touch behavior remains
a supplemental scenario lane and is not presented as a hardware-labelled
screenshot.

The output under `docs/img/` is organized per board:

| Path | Contents |
| :--- | :--- |
| `docs/img/<board>/pages/` | Complete default-theme page set for that panel: 55 pages on StickS3 and StickC, and 54 on Core, T-Deck, T-Watch Ultra and T-Beam Supreme, which omit Legend. |
| `docs/img/<board>/<theme>/` | Representative 12-page gallery for `default`, `dark` and `mono` on every board. |
| `docs/img/<board>/boot-splash.png` | Boot splash drawn before LVGL starts, one per board. |
| `docs/img/*.png`, `dark-*.png` | Flat StickS3 primary detail set used by the sections above, plus the volume pass. |
| `docs/img/scroll/<theme>/` | StickS3 scroll continuation frames for the long settings pages. |
| `docs/img/textsize/<size>/` | StickS3 Default-theme Text size gallery (Small, Normal, Large). |
| `docs/img/states/` | Error and empty-state captures from dedicated scenarios. |

The representative galleries for the three original M5 panels follow.

### M5StickS3, M5StickC-Plus (135x240)

![Boot splash](img/s3/boot-splash.png)

| Default | Dark | Mono Furble |
| :--- | :--- | :--- |
| ![](img/s3/default/main.png) | ![](img/s3/dark/main.png) | ![](img/s3/mono/main.png) |
| ![](img/s3/default/settings.png) | ![](img/s3/dark/settings.png) | ![](img/s3/mono/settings.png) |
| ![](img/s3/default/remote.png) | ![](img/s3/dark/remote.png) | ![](img/s3/mono/remote.png) |

The 135x240 layout uses 24 px menu icons and wraps long names. The Default and
Dark themes fill the focused row with dark blue and white text; Mono Furble
uses a dark orange fill with white text and white icons.

### M5StickC (80x160)

![Boot splash](img/stickc/boot-splash.png)

| Default | Dark | Mono Furble |
| :--- | :--- | :--- |
| ![](img/stickc/default/main.png) | ![](img/stickc/dark/main.png) | ![](img/stickc/mono/main.png) |
| ![](img/stickc/default/settings.png) | ![](img/stickc/dark/settings.png) | ![](img/stickc/mono/settings.png) |
| ![](img/stickc/default/remote.png) | ![](img/stickc/dark/remote.png) | ![](img/stickc/mono/remote.png) |

The 80x160 layout drops menu icons, clamps the text size to Normal, and scrolls
pages longer than the panel.

### M5Stack Core Basic (320x240)

![Boot splash](img/core/boot-splash.png)

| Default | Dark | Mono Furble |
| :--- | :--- | :--- |
| ![](img/core/default/main.png) | ![](img/core/dark/main.png) | ![](img/core/mono/main.png) |
| ![](img/core/default/settings.png) | ![](img/core/dark/settings.png) | ![](img/core/mono/settings.png) |
| ![](img/core/default/remote.png) | ![](img/core/dark/remote.png) | ![](img/core/mono/remote.png) |

The 320x240 layout uses a four-column icon grid for the Home, Settings and
Connected pages and 48 px icons. Grid rows are content-sized so every name is
visible under its icon; Settings scrolls because four rows are taller than the
viewport. The physical-button Core Basic has three indicators in a bottom
navigation bar, and its row has no GPS UART, so GPS Data shows the no-fix state
above.

### LilyGO T-Deck (320x240)

![Boot splash](img/tdeck/boot-splash.png)

| Default | Dark | Mono Furble |
| :--- | :--- | :--- |
| ![](img/tdeck/default/main.png) | ![](img/tdeck/dark/main.png) | ![](img/tdeck/mono/main.png) |
| ![](img/tdeck/default/settings.png) | ![](img/tdeck/dark/settings.png) | ![](img/tdeck/mono/settings.png) |
| ![](img/tdeck/default/remote.png) | ![](img/tdeck/dark/remote.png) | ![](img/tdeck/mono/remote.png) |

The T-Deck shares the 320x240 landscape grid with the Core. Its controls are
the trackball roll/click and the keyboard Backspace/Enter keys; there is no
touch panel. The simulator page set is under `docs/img/tdeck/pages/`. The board
row has no PMIC or full battery gauge: it reads battery voltage only from the
GPIO4 2:1 divider (the ratio comes from the vendor example and is bench
UNVERIFIED), with no level, current or charge state, so Low battery and Auto off
stay off. There is no software power-off, IR, IMU or RTC. The pure GT911 touch
driver and its host test are groundwork for the T-Deck Plus panel only; the
part is bench-gated and not wired into the image. Optional IR, Feedback and
Storage pages in the captures use the simulator capability flags and are not
claims about fitted T-Deck hardware. The T-Deck and T-Deck Plus have not been
hardware-verified.

### LilyGO T-Watch Ultra (410x502)

![Boot splash](img/twatch-ultra/boot-splash.png)

| Default | Dark | Mono Furble |
| :--- | :--- | :--- |
| ![](img/twatch-ultra/default/main.png) | ![](img/twatch-ultra/dark/main.png) | ![](img/twatch-ultra/mono/main.png) |
| ![](img/twatch-ultra/default/settings.png) | ![](img/twatch-ultra/dark/settings.png) | ![](img/twatch-ultra/mono/settings.png) |
| ![](img/twatch-ultra/default/remote.png) | ![](img/twatch-ultra/dark/remote.png) | ![](img/twatch-ultra/mono/remote.png) |

The 410x502 portrait AMOLED uses the wide list layout rather than the 320x240
grid. Its two keys are BOOT (select) and the power key (click moves focus and
wraps; hold 0.8 s goes back). The CST9217 touch driver and its I2C port adapter
exist as host-tested groundwork, but neither is wired into the image yet and
the touch path is bench-gated, so no touch controls are claimed here. The
complete default page set is under `docs/img/twatch-ultra/pages/`; the hardware
is unverified and the simulator does not model the physical AMOLED
brightness/contrast.

### LilyGO T-Beam Supreme (128x64)

![Boot splash](img/tbeam-supreme/boot-splash.png)

| Default | Dark | Mono Furble |
| :--- | :--- | :--- |
| ![](img/tbeam-supreme/default/main.png) | ![](img/tbeam-supreme/dark/main.png) | ![](img/tbeam-supreme/mono/main.png) |
| ![](img/tbeam-supreme/default/settings.png) | ![](img/tbeam-supreme/dark/settings.png) | ![](img/tbeam-supreme/mono/settings.png) |
| ![](img/tbeam-supreme/default/remote.png) | ![](img/tbeam-supreme/dark/remote.png) | ![](img/tbeam-supreme/mono/remote.png) |

The 128x64 panel uses a compact layout: 10 px icons and header glyphs, 10 px
menu type (12 px at the Large text setting), a 13 px header and two to three
visible rows with vertical scrolling for the rest. The complete page set is
under `docs/img/tbeam-supreme/pages/`. The hardware is an untested bench port
with a 128x64 1-bit SH1106 OLED; the simulator renders colour at the same
geometry rather than modeling the 1-bit panel, so the screenshots do not prove
readability or contrast on the physical OLED. The T-Beam has only BOOT (left)
and the power key (select), with no third key. The simulator and firmware both
pin M5GFX at the display-less StampS3 family, so the T-Beam layout has no Stick
Legend submenu and its complete default page set is the 54-page set without
`settings-legend`.

## Level and IMU diagnostics

Enable `Settings` > `Sensors` > `IMU`, then press the Sensors page's Restart
button. The setting is off by default. After restart, **Level** appears on the
home menu and in Connected, and **IMU** appears under Settings > Diagnostics.
The level follows roll and pitch and rotates to the side-bubble view when the
device is laid over.

![Level, portrait](img/pending-28/level-portrait.png)
![Level, side bubble tube off center](img/pending-28/level-bubble.png)
![IMU diagnostics](img/pending-28/imu-diag.png)

The level page shows a bubble that tracks device tilt. Holding the device level
centers the bubble; tilting moves it off center along the side tube. The IMU
diagnostics page shows the raw acceleration readout. Simulator scenarios cover
both orientations and all supported panel sizes; physical axis/sign and rotated
DMA behavior remain hardware checks.

## Pages that are actions, not screens

Four names in the simulator's page map have no screen of their own, so there is
nothing to photograph. Each is a menu entry that acts, or that loads another
page:

- **Off** (`power_off`): the main menu tile calls the power-off path directly, so
  the device stops with the main menu still on screen and the tile's own page is
  never loaded.
- **Disconnect** (`remote_disconnect`): the Connected entry drops the camera and
  returns to the main menu.
- **Interval** (`remote_timer`) and **GPS Data** (`remote_gps`): the Connected
  entries load the shared Timer and GPS Data pages, so `ui.page` reports `timer`
  and `gps_data` there and the entry's own page stays unloaded.

Every other page in the map is pictured in this tour.

## Screen coverage matrix

The matrix lists every page in the simulator's page map and the panels where a
complete default-theme capture exists. `yes` means the page was captured on
that panel; `n/a` means the page is not built in that panel's layout. Every file
stem resolves to `docs/img/<board>/pages/<stem>.png`, except `boot-splash`
which is `docs/img/<board>/boot-splash.png` and `feedback-volume` which is the
flat `docs/img/feedback-volume.png`.

| Page (`ui.page`) | File stem(s) | S3 135x240 | StickC 80x160 | Core 320x240 | T-Deck 320x240 | T-Watch Ultra 410x502 | T-Beam 128x64 | Notes |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| Boot splash | `boot-splash` | yes | yes | yes | yes | yes | yes | Drawn before LVGL at `docs/img/<board>/boot-splash.png`; one per board. |
| Main / home | `main` | yes | yes | yes | yes | yes | yes | Core/T-Deck/T-Beam scroll at the normal text size; T-Beam shows 2-3 rows. |
| Connect list | `connect-list` | yes | yes | yes | yes | yes | yes | Saved-camera list; Connect/Delete stay disabled when empty. |
| Scan list | `scan-list` | yes | yes | yes | yes | yes | yes | Fake scan fixture; see also `docs/img/states/scan-finished.png`. |
| Delete list | `delete-list` | yes | yes | yes | yes | yes | yes | Saved-camera list. |
| Connecting overlay | `connecting` | yes | yes | yes | yes | yes | yes | Progress modal. |
| Connected menu | `connected` | yes | yes | yes | yes | yes | yes | Live session page. |
| Remote shutter | `remote` | yes | yes | yes | yes | yes | yes | Physical-button layout. |
| IR page | `ir` | yes | yes | yes | yes | yes | yes | Capability-gated; simulator capture flag reports an IR LED. |
| Cameras | `cameras` | yes | yes | yes | yes | yes | yes | Live session page. |
| Bulb page | `bulb-menu` | yes | yes | yes | yes | yes | yes | Duration row, bulb hint and Start. |
| Bulb duration | `bulb` | yes | yes | yes | yes | yes | yes | Duration spinner. |
| Bulb run | `bulb-run` | yes | yes | yes | yes | yes | yes | Opened through Start in the scenario. |
| Intervalometer run | `timer-run` | yes | yes | yes | yes | yes | yes | Run page opened through Interval/Start. |
| Timer settings | `settings-timer` | yes | yes | yes | yes | yes | yes | Count, Delay, Shutter, Wait rows. |
| Timer value pages | `timer-count`, `timer-delay`, `timer-shutter`, `timer-wait` | yes | yes | yes | yes | yes | yes | Count/Delay/Shutter/Wait spinners. |
| GPS Data | `gps-data` | yes | yes | yes | yes | yes | yes | Core has no GPS UART: its capture shows the no-fix placeholders. |
| GPS Satellites | `gps-satellites` | yes | yes | yes | yes | yes | yes | Fixed eight-satellite simulator fixture. |
| Raw NMEA | `gps-nmea` | yes | yes | yes | yes | yes | yes | Scrolls on the smallest panels. |
| Settings root | `settings` | yes | yes | yes | yes | yes | yes | Legend row appears only on StickS3 and StickC. |
| Display | `settings-display`, `settings-display-bottom` | yes | yes | yes | yes | yes | yes | Top view and scrolled bottom view. |
| Features | `settings-features` | yes | yes | yes | yes | yes | yes | Long scrolling list. |
| Sensors | `settings-sensors` | yes | yes | yes | yes | yes | yes | IMU switch and Gestures entry. |
| Gestures | `settings-gestures` | yes | yes | yes | yes | yes | yes | Wake gesture, double-tap shutter, warning. |
| Infrared settings | `settings-infrared` | yes | yes | yes | yes | yes | yes | Capability-gated. |
| GPS settings | `settings-gps` | yes | yes | yes | yes | yes | yes | Receiver rows appear when GPS is on. |
| GPS receiver subpages | `gps-baud`, `gps-rate`, `gps-sentences`, `gps-constellation`, `gps-power`, `gps-assist`, `gps-hold`, `gps-platform` | yes | yes | yes | yes | yes | yes | One page per receiver option. |
| Time | `settings-time` | yes | yes | yes | yes | yes | yes | Zone roller and clock rows. |
| Theme | `settings-theme` | yes | yes | yes | yes | yes | yes | Roller plus Restart. |
| Text size | `settings-text-size` | yes | yes | yes | yes | yes | yes | Options vary by board clamp. |
| Bluetooth | `settings-bluetooth` | yes | yes | yes | yes | yes | yes | TX Power and radio settings. |
| TX Power | `tx-power` | yes | yes | yes | yes | yes | yes | Adaptive switch and transmit-power slider. |
| About | `settings-about` | yes | yes | yes | yes | yes | yes | Scrolls on all panels except the 410x502 T-Watch Ultra. |
| Power | `settings-power` | yes | yes | yes | yes | yes | yes | Battery Saver, CPU speed, display/battery policy rows. |
| Battery | `battery` | yes | yes | yes | yes | yes | yes | Rows depend on the battery capabilities. |
| Feedback | `settings-feedback` | yes | yes | yes | yes | yes | yes | Capability-gated submenu. |
| Feedback Events | `feedback-events` | yes | yes | yes | yes | yes | yes | Per-event switch mask. |
| Feedback Volume | `feedback-volume` | flat only | n/a | n/a | n/a | n/a | n/a | Exists only while the output includes sound; captured at `docs/img/feedback-volume.png` by `docs-screenshots-volume.txt`. |
| Diagnostics | `settings-diagnostics` | yes | yes | yes | yes | yes | yes | Menu of status pages. |
| Device info | `diag-device-info` | yes | yes | yes | yes | yes | yes | Chip, cores, flash, heap, uptime, reset reason. |
| Power state | `diag-power-state` | yes | yes | yes | yes | yes | yes | CPU, sleep, power-lock rows. |
| BLE | `diag-ble` | yes | yes | yes | yes | yes | yes | Live BLE status. |
| Storage | `settings-storage` | yes | yes | yes | yes | yes | yes | Capability-gated; simulator flags report a mounted card. |
| Legend | `settings-legend` | yes | yes | n/a | n/a | n/a | n/a | Only the Stick legend layout carries it. |
| Camera pairing modal | `camera-pairing` | yes | yes | yes | yes | yes | yes | Needs a camera pairing request seam. |
| Companion pairing modal | `companion-pairing` | yes | yes | yes | yes | yes | yes | Injected pending pairing PIN. |
| Level / IMU diagnostics | supplemental | pending-28 | n/a | n/a | n/a | n/a | n/a | `docs/img/pending-28/` preserves the existing Level and IMU captures; scenarios cover all panels. |

The page-map names `power_off`, `remote_disconnect`, `remote_timer` and
`remote_gps` are action entries, not screens of their own; see
[Pages that are actions, not screens](#pages-that-are-actions-not-screens).

### Error and empty states

| State | Capture | How it is reached |
| :--- | :--- | :--- |
| No saved cameras | `img/states/main-no-saved-camera.png` | `sim/scripts/docs-states.txt` (`seed fauxny false`, `seed ble_peers fuji`): Connect and Delete stay disabled. |
| Scan finished with no automatic connect | `img/states/scan-finished.png` | Same `docs-states.txt` walk: Scan page left open until the 60 s timeout; shows `Scan finished` and Rescan. |
| Camera already saved | `img/states/already-saved.png` | `sim/scenarios/e2e/scan-already-saved.txt`: `seed ble_peers fuji`, `seed ble_saved true`, scan row 0; `Already saved` dialog. |
| Connection failed | `img/states/connect-failed-notouch.png` | `sim/scenarios/e2e/connect-error-notouch-dismiss.txt`: `seed connect_fail true`, Connect; error dialog with OK focused for physical buttons. |
| No fix / no receiver | `img/core/pages/gps-data.png` | Core page without a GPS UART, or any receiver before its first fix; placeholder rows and receiver state rows. |

### Status surfaces without a device screen

The device UI does not have dedicated screens for network, MQTT, WebUI or OTA
status. The LVGL pages that are present are the status pages listed above
(header connection/battery/GPS icons, GPS Data/Satellites/Raw NMEA, Battery,
Device info, Power state and BLE). Wi-Fi/Ethernet configuration, the HTTPS
WebUI, MQTT connection state and OTA update state are reached through the USB
console commands or the WebUI itself; their reference is
[WebUI and REST API](webui.md), [console commands](console-commands.md) and the
[MQTT protocol](protocols/mqtt.md). No screenshot here claims a device screen
for those services.

## Capturing the screenshots

All images are generated headlessly from the SDL simulator with synthetic
fixtures (`fauxny`, `gps`, `saved_camera`, `imu` and optional capability flags);
no Wi-Fi password, token or real camera data is present in any capture. The
reproducible entry point is:

```sh
FURBLE_DEP_ROOT=<m5stick-s3 libdeps> FURBLE_LVGL_DIR=<lvgl-9.4.0> \
  sh sim/scripts/docs-capture.sh
```

`sim/scripts/docs-capture.sh` builds each panel with `FURBLE_SIM_RIG=0`, captures
the boot splash, the three-theme representative gallery, and the complete
default-theme page set for all six boards, then runs the StickS3 flat default,
dark, volume, scroll-strip and text-size passes. It also runs
`sim/scripts/docs-states.txt` and the two certified error-dialog scenarios into
`docs/img/states/`, so the single command reproduces every image referenced
here. It finishes with `python3 tools/optimize_png.py docs/img` to recompress
every PNG losslessly and syncs the existing `docs/wiki/img` mirror files from
the same outputs.

The board list is configurable for a quicker run:

```sh
FURBLE_SIM_BOARDS="s3 core" sh sim/scripts/docs-capture.sh
```

A single page set can be recaptured with the built simulator:

```sh
SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy \
  FURBLE_SIM_NO_TOUCH=1 FURBLE_SIM_IR=1 FURBLE_SIM_FEEDBACK=1 FURBLE_SIM_SD=1 \
  sim/build-docs/s3/furble-sim --script sim/scripts/docs-screenshots.txt \
  --out /tmp/furble-capture
```

The directory can be any scratch path; the capture uses only synthetic fixtures.

The four error/empty state captures come from `sim/scripts/docs-states.txt`,
`sim/scenarios/e2e/connect-error-notouch-dismiss.txt` and
`sim/scenarios/e2e/scan-already-saved.txt`; see `docs/img/states/` and the
[UI screenshot audit](ui/UI_AUDIT.md).

## What the simulator models

The screenshots come from the SDL simulator, which runs the real UI code over
modeled M5StickC, M5StickS3, M5Stack Core, LilyGO T-Deck, LilyGO T-Watch Ultra
and LilyGO T-Beam Supreme panels. The simulator now models the pages that used
to be described in words only:

- **Boot splash**: captured through a dedicated hook that snapshots the splash
  before the LVGL UI replaces it (`FURBLE_SIM_CAPTURE_SPLASH`).
- **Scan, Connect, and Delete list pages**: a seeded saved camera and a fake scan
  populate the lists so they render with entries.
- **Infrared, Feedback, and Storage submenus**: the sim reports an IR LED, a
  feedback output, and a mounted SD card (behind the `FURBLE_SIM_IR`,
  `FURBLE_SIM_FEEDBACK`, and `FURBLE_SIM_SD` capture flags) so the submenus
  render. These flags are sim only and never change the on-device hardware
  detection.
- **Scroll strips for long pages**: pages taller than the panel are captured
  frame by frame with the sim scroll action, so the walkthrough pictures every
  row and not just the top (`sim/scripts/docs-scroll.txt`, output under
  `docs/img/scroll/<theme>/`).
- **Connected-session pages and settings submenus**: the Cameras list, the
  Interval and Bulb run pages (opened through their real Start buttons), the IR
  page and every GPS and Timer submenu are captured too, so each page in the page
  map is either pictured above or explained in
  [Pages that are actions, not screens](#pages-that-are-actions-not-screens).
- **Every modeled panel**: `docs/img/<board>/pages/` holds the complete default
  page set for each board, and `docs/img/<board>/<theme>/` holds the
  representative theme gallery. The T-Watch Ultra, T-Deck and T-Beam Supreme
  screenshots use the same production UI compiled for their panel tier; they do
  not certify the physical panels, 1-bit SH1106 rendering, touch hardware or
  radio timing. The T-Deck simulator models the voltage-only GPIO4 battery path
  and the T-Beam uses the same display-less StampS3 M5GFX mapping as the
  firmware; the CST9217 and GT911 touch drivers are host-tested groundwork and
  are not wired into either board image.

To regenerate the whole matrix, build the simulator (see `sim/CLAUDE.md`) and run
`sim/scripts/docs-capture.sh`, which rebuilds the sim once per panel class and
drives the capture scenarios for each theme with every optional feature enabled.
The single-board default and dark sets come from `sim/scripts/docs-screenshots.txt`
and `sim/scripts/docs-screenshots-dark.txt`, and the scroll strips from
`sim/scripts/docs-scroll.txt`. The default page set for the panels without the
Stick Legend submenu comes from `sim/scripts/docs-screenshots-nolegend.txt`.
