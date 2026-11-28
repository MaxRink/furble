# WebUI and REST API

The WebUI is compiled for M5StickS3, M5Stack Core2, the headless S3 profile and
Waveshare ESP32-S3-ETH. The 4 MB profiles do not compile it. On M5StickS3 the
measured internal heap was below the server floor before plan 305, so the
setting could be saved but HTTPS stayed closed with a log line; the device no
longer boot-loops. Plans 305 and 308 are inferred to clear the floor, but the
result still needs hardware confirmation. The Core2, headless and Waveshare
profiles are expected to fit but have not all been measured.

## Enable it

Use the USB console or one-shot provisioning to configure WiFi and a companion
password. Then enable the WebUI:

```text
companion password set your-long-password
settings set web_ui on
settings set wifi on
```

Open `https://DEVICE-IP/`. The certificate is unique and self-signed, so the
browser shows a first-use warning. Compare its SHA-256 fingerprint with the
`webui` fingerprint printed on the USB log before accepting it. Use `furble` as
the HTTP username and the companion password as the password.

## Memory budget

The WebUI is optional because it is the largest internal-RAM consumer in the
network profiles. Both WebUI tasks must stay in internal RAM: the supervisor
starts and stops the server, and the HTTPS task runs settings reads and writes,
including NVS commits. A PSRAM task stack is unsafe there because the flash
cache is disabled during NVS writes.

Measured on the M5StickS3 debug image with WiFi connected, companion disabled,
before the #392 budget work:

```text
heap.internal.free: 6827
heap.internal.largest_block: 6388
```

The old fixed 320-pixel-wide LVGL draw buffers (two 10,240-byte buffers even on
the 135x240 panel), an 8 KiB supervisor and a 12 KiB HTTPS task did not fit. The
current firmware sizes the two draw buffers to the detected panel, reduces the
StickS3 WiFi static RX pool from 10 to 6 (dynamic RX stays 32), keeps the
supervisor at 3 KiB and the HTTPS task at 8 KiB, and creates the TLS identity
before the radios take the heap.

The general internal-RAM pass in plan 305 adds four more changes that matter
here:

- The StickS3 main stack drops from 16 KiB to 12 KiB in plan 305. Plan 308
  briefly reduced it to 8 KiB; plan 311 reverted that after the MQTT path
  overflowed it on hardware. The TLS identity runs on its own 12 KiB internal
  task at boot and the main task waits for it.
- The StickS3 IR task stack moves to PSRAM, because that task only drives RMT
  and never touches NVS.
- Narrow panels halve the LVGL partial rows, so each StickS3 draw buffer drops
  from 4,320 to 2,160 bytes. Two internal DMA buffers are still required.
- The headless and Waveshare S3 images now keep mbedTLS allocations in PSRAM,
  the same setting the StickS3 already used.

The HTTPS server admits two client sockets. ESP-IDF reserves three additional
internal sockets per server for its listener and accept bookkeeping, so the
actual total is five. The two `sock_db` client records cost 384 bytes, which is
already included in the floor below.

## Memory pressure

Every board aborts on a failed allocation, so the firmware sheds optional
services before the heap runs out. A governor in the UI loop reads the internal
heap once a second. Three low readings in a row pause services in this order;
the saved settings never change:

| Level | Enter when | Paused | Leave when (five readings) |
| :--- | :--- | :--- | :--- |
| `amber` | free < 12,288 or largest < 8,192 | WebUI server | free >= 20,480 and largest >= 12,288 |
| `red` | free < 8,192 or largest < 6,144 | WebUI server and MQTT client | free >= 19,456 and largest >= 10,240; while the MQTT event queue is not yet allocated and has to be internal (a board without PSRAM), add its 11,996 bytes |

The thresholds keep room for a camera connect, whose 4 KiB control task must
always fit. A level is left only when the paused service fits above it again,
so a returning service cannot pause itself straight away. Services return one
level at a time, each through its own start gate below. The WebUI supervisor,
the MQTT owner, BLE, the companion and WiFi keep running. `status` on the
console prints `memory_pressure`, and the log reports each change:

```text
memory pressure normal -> amber: free=11991 largest=10228
```

A camera connect does not wait for three readings. Before a new camera's
control task, command queue and record are allocated (4,896 bytes on the S3
boards, most of it the 4 KiB task stack), the governor checks whether they
would take the heap into `amber` or `red`, and enters the level at once if so.
It then wakes the WebUI supervisor, so the server stops shortly after the
control task is created, usually before the connected page and the Bluetooth
link take their share.
Nothing orders those tasks, so it is not guaranteed. A connect to a camera
that is already a target admits nothing, and connects from the screen, the
console and the companion are admitted one at a time. The log line names the
admitted bytes:

```text
memory pressure normal -> amber before a 4896-byte allocation: free=13895 largest=12132
```

The server returns through the normal exit after the camera disconnects. A
board with headroom sheds nothing. On boards with PSRAM and an LVGL image cache
(the StickS3) the decoded icon pixels live in PSRAM, and the UI empties the
image cache when the camera session ends, which returns its per-icon
bookkeeping from internal RAM too. The Main page decodes its own icons once
again and keeps them cached.

The thresholds are derived from the firmware's own sizes and are not yet
checked against a hardware reading of a busy session.

## Start gate

The server refuses to start below a conservative internal-heap floor instead of
resetting the device. On the USB log look for:

```text
HTTPS stays closed: internal free N, largest N (need 20480/12288)
```

or

```text
Authenticated WebUI listening on HTTPS port 443 (internal free N, largest N)
```

Separate log lines report the supervisor and HTTPS stack headroom after the
first response; those are the numbers to collect for a new board.

The TLS identity is normally created at boot, before WiFi and the display take
their share of the heap. When the WebUI is first turned on at runtime and no
identity is stored yet, the one-shot 12 KiB identity task starts only with
20,864 bytes free and a 12,672-byte block. Below that the task is not created,
HTTPS stays closed, and the log says:

```text
TLS identity not generated: internal free N, largest N (need 20864/12672). HTTPS stays closed; reboot or change a setting once more internal RAM is free to retry.
```

Reboot with the WebUI setting on, or change a setting once more internal RAM is
free, to try again. Nothing is written to NVS until the identity is generated.
The floor covers the stack, the task overhead and the 8 KiB mbedTLS working
heap that key generation needs on a board where mbedTLS is internal. Every
WebUI board, the Core2 included since plan 314 PR 8, keeps that heap in PSRAM,
so the floor is conservative there. It is kept so the gate does not depend on
the PSRAM placement.

| Build | Radio | PSRAM used | Internal free | WebUI |
| :--- | :--- | :--- | :--- | :--- |
| `m5stick-s3` (M5StickS3) | WiFi + BLE | 8 MB, mbedTLS in PSRAM | **13.5 KiB free / 12.8 KiB largest measured before plan 305**; **27.4 KiB free / 25.6 KiB largest measured after plan 305 with WebUI off**; **30.0 KiB free / 28.7 KiB largest measured with the 8 KiB main-stack experiment**; **about 25.9 KiB free inferred after plan 311 reverts the main stack to 12 KiB**; the largest block after plan 311 is not inferred | **Measured as not fitting before plan 305: the server gate stayed closed at 13.5 KiB free / 12.8 KiB largest with WebUI off. Later plans move some consumers to PSRAM; the gate is inferred to pass, but hardware has not confirmed it. Do not call it supported until a TLS handshake, a settings write and a soak pass.** |
| `m5stack-core2` | WiFi + BLE | 8 MB enabled since plan 314 PR 8; mbedTLS and NimBLE host memory in PSRAM | Not measured | Expected to fit |
| `esp32-s3-headless` | WiFi + BLE | 8 MB enabled; mbedTLS and NimBLE host memory in PSRAM | Not measured; no display buffers | Expected to fit |
| `waveshare-s3-eth` (ESP32-S3) | Ethernet (WiFi optional) | 8 MB enabled; mbedTLS and NimBLE host memory in PSRAM | Not measured; WiFi RX pool not allocated while wired | Expected to fit |

The StickS3 has two real measurements. Before plan 305 it had 13.5 KiB free /
12.8 KiB largest internal bytes before the WebUI supervisor, and 10.6 KiB /
9.7 KiB with the 3 KiB supervisor. The server floor is 20,480 / 12,288 bytes,
so the listener stayed closed. That is the important negative result and the
reason the fail-closed gate exists. Plan 314 later raised the supervisor to
3.5 KiB, with floors of 4,608 / 4,096 bytes, because ESP-IDF Log V2 adds 144
bytes to its deepest logging path. Plan 314 PR 4c raised it again to 4 KiB,
with floors of 5,120 / 4,608 bytes, once the stack walk counted the panic
handler, which an assert on the supervisor runs on the same stack. After
plan 305 the measured pair with WebUI off is 27.4 KiB free / 25.6 KiB largest.

Plan 305 removed about 14.6 KiB of steady internal allocations from the debug
image (12.5 KiB in a release image). Plan 311 reverts the 4 KiB main-stack cut
from plan 308 and moves the 9.2 KiB MQTT event queue to PSRAM. Against the
30.0 KiB measurement taken with the 8 KiB stack, the 12 KiB stack leaves about
25.9 KiB free before the WebUI supervisor. The HTTPS task and its TLS session
still need about 18.7 KiB, which leaves about 7 KiB of internal heap. The
largest block after plan 311 is not inferred. Treat the result as a hardware
question, not a support claim, until the gate, the handshake and a soak pass on
the board. If it is unstable, the existing gate fails closed instead of
resetting. The other board rows are
configuration arithmetic until someone runs `perf heap` and opens the page on
each board. The 4 MB profiles do not compile the WebUI.

The server stays closed when the WebUI setting is off, WiFi has no address, the
companion password is unset or unreadable, the TLS identity cannot be loaded,
or the internal-heap floor is not met.

"WiFi has no address" is answered from the live interface, not from the last
address the station reported. `WiFi::assignedAddress()` asks esp-netif for an
interface that is up with a non-zero IPv4 address and returns that address, and
`/api/status` takes both `connected` and `ip` from that one answer. A lost DHCP
lease therefore closes the listener on the next supervisor poll and shows
`connected:false` with an empty `ip` until a new lease arrives, and a new lease
shows its address before `GOT_IP` fills the cache instead of `connected:true`
with an empty `ip`. On Ethernet builds `Ethernet::getIP()` answers the same way
for the wire. Before plan 342 the cached address kept both claims alive: the
page and the listener said connected on an address that no longer carried
traffic, while MQTT, which already queried the live interfaces, had recovered on
its own.

An out-of-memory start keeps the stored identity; only a rejected
certificate/key pair is replaced. Changing the companion password remains a USB
console or provisioning action; clearing it closes the listener on the next
WebUI reload.

## API

Every route requires HTTP Basic authentication inside HTTPS. Mutation routes
require `Content-Type: application/json`.

| Method | Route | Purpose |
| :--- | :--- | :--- |
| `GET` | `/api/status` | Firmware, control, network, battery and shutter state. |
| `GET` | `/api/cameras` | Saved cameras with stable ids and connection state. |
| `POST` | `/api/cameras` | `{"action":"connect","id":ID}` or `{"action":"disconnect"}`. |
| `POST` | `/api/shutter` | `press`, `release`, `focus_press`, `focus_release`, or `hold` with `ms`. |
| `GET` | `/api/settings` | Shared settings catalog. Secret values are redacted. |
| `POST` | `/api/settings` | `{"id":WIRE_ID,"value":VALUE}` through production provisioning validation. |

Connect and control responses confirm that work was accepted into its owner
queue. Poll status for completion. Timed holds are limited to 60 seconds.

A repeated press is idempotent within one complete Control target session. A
user disconnect followed by a new connect creates a new target session, clears
the old held ownership and allows the next press to reach the new session even
when both transitions occur between WebUI supervisor polls.

Automatic BLE link recovery keeps the same target session. It intentionally
keeps held and pending-release ownership so surviving cameras remain protected
and furble does not guess what a vendor retained across link loss. After an
automatic reconnect, send an explicit `release` before sending another `press`.

Self-signed TLS protects the password and traffic from passive capture. On the
first connection, fingerprint comparison is what protects against an active
local man-in-the-middle. The certificate persists in NVS, so a changed
fingerprint is a reason to stop unless NVS was intentionally erased.
The private key has the same at-rest protection as the other NVS credentials.
Production deployments that require resistance to physical flash extraction
must enable and provision ESP-IDF NVS encryption as a separate release step.
