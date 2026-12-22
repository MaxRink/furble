# 342 - WebUI network state after a DHCP lease loss

Status: merged as #485 (`7caf0468`). The four follow-ups that review rows 3 to
6 recorded are implemented on `fix/342-status-ip-race`, see
[Follow-up: one live answer for connected and ip](#follow-up-one-live-answer-for-connected-and-ip).
The original PR, with host coverage and docs included,
touches `src/FurbleWiFi.cpp`, `src/FurbleWebUI.cpp`, `include/FurbleWiFi.h`,
`include/FurbleWebUI.h`, the WiFi and WebUI host doubles and tests,
`sim/FurbleWiFi.cpp` and the matching docs. No hardware run: the defect and the
fix are event and interface bookkeeping, and both host doubles drive the
production handler. The independent review of `91d2d04b` passed with seven
non-blocking findings; the two closed in this PR and the five recorded
follow-ups are in [342-review-feedback.md](342-review-feedback.md).

## Defect

After a DHCP lease loss the WebUI kept reporting a connected network on an
address that no longer carried traffic, while MQTT recovered on its own.

`FurbleWiFi::ensureStarted()` registered `WIFI_EVENT` and
`IP_EVENT_STA_GOT_IP` only. Nothing cleared the cached address when the station
lost its lease, so `WiFi::status_t.connected` and `status_t.ip` kept the values
the last `GOT_IP` wrote.

Two WebUI surfaces read that cache:

- `WebUI::networkReady()` decided whether the HTTPS server may run, from
  `status.connected && !status.ip.empty()`.
- `/api/status` reported `network.connected` and `network.ip` from the same
  snapshot, which is the "Network" row the browser renders.

`MQTT::networkReady()` already asked the opposite question of the live stack:
any `esp_netif` that is up with a non-zero IPv4 address. After a lease loss the
station kept listening for a browser on a dead address, or served a page that
claimed a connection the station no longer had, while MQTT reconnected as soon
as an address came back. The two surfaces disagreed because they read different
sources, not because the station behaved differently.

## Why the cache alone cannot be the fix

ESP-IDF does not deliver `IP_EVENT_STA_LOST_IP` synchronously with the loss. The
default station netif configures `.lost_ip_event = IP_EVENT_STA_LOST_IP`
(`components/esp_netif/include/esp_netif_defaults.h:51`), and the ip-lost timer
posts it only after it observes that the netif address went to zero
(`components/esp_netif/lwip/esp_netif_lwip.c:1483-1516`, timer period
`CONFIG_ESP_NETIF_IP_LOST_TIMER_INTERVAL`, 120 in the seven board
`sdkconfig.<board>` files; the six `sdkconfig.<fragment>` files do not set it
and are merged into a board file that does). The published commit message says
"in every committed sdkconfig", which overstates that; this paragraph is the
corrected wording. A cache kept in step by that event can therefore be stale for
up to two minutes, which is longer than the WebUI supervisor period (500 ms) and
the MQTT reconnect retry.

So the work is split: the event keeps the cache honest for the console, NTP and
`WiFi::status_t`, and the readiness answer is read from the interface so it is
correct before any event arrives. The second half is what makes the two
surfaces agree at every instant, not just after the event.

## Event flow

Before:

```text
lease lost -> esp-netif resets ip_info, arms the ip-lost timer
           -> (up to 120 s) IP_EVENT_STA_LOST_IP  [no handler]
           -> WiFi cache keeps connected=true and the old ip
           -> WebUI gate stays open, /api/status says connected on a dead ip
           -> MQTT live netif query says down and retries
```

After:

```text
lease lost -> esp-netif resets ip_info (address 0)
           -> WebUI gate and /api/status read the live netif: false at once
           -> IP_EVENT_STA_LOST_IP: handler clears g_GotIp and g_Ip under
              g_StateMutex and notifies the Wi-Fi worker
           -> worker runs serviceEventStorage(); a queued NTP start declines
              because startNtp() re-reads g_GotIp
           -> DHCP recovers: esp-netif assigns the address, GOT_IP restores the
              cache, the gate reopens and MQTT connects
```

The handler stays on the default event task and follows the existing rules: it
takes a mutex, calls `std::string::clear()` (no allocation and no free), logs
one line and posts a task notification. It opens no NVS handle, reads no
setting, starts or stops no SNTP client and touches no driver.

The event is ignored when `g_ConnectRequested` is false, because a deliberate
`wifi disconnect` or `wifi disable` already cleared the same fields and its own
driver stop also drops the address. That keeps the log quiet during an
intentional stop.

## Decisions

- `WiFi::status_t.connected` stays true after a lost lease. The station is
  still associated, and clearing the flag would drop the worker out of its
  connected branch into the reconnect loop, where `esp_wifi_connect()` on an
  associated station fails and feeds the failure counters until the station
  stops. The lost address is visible as an empty `status_t.ip`, and
  `hasAssignedAddress()` is the readiness answer.
- A running SNTP client is not stopped by the event. Stopping it means
  `esp_netif_sntp_deinit()` under `g_NtpMutex` on the event task, which is the
  blocking work the handler must not do. The client keeps its configured server
  until the next disconnect, and it recovers with the address.
- `WiFi::hasAssignedAddress()` is a `WiFi` member rather than a new shared
  header so the station netif stays private and no new ESP-IDF type appears in a
  public header (the coupling ratchet counts those). `MQTT::networkReady()`
  keeps its own generic loop on purpose: it must not bind to Wi-Fi, because a
  wired netif satisfies it just as well.
- The WebUI keeps its `FURBLE_ETHERNET` branch. The station query answers for
  the radio, the Ethernet branch answers for the wire, as before. The wire
  branch is still a cache: `Ethernet::isConnected()` and `getIP()` are written
  only by the `IP_EVENT_ETH_GOT_IP` and `IP_EVENT_ETH_LOST_IP` handlers
  (`src/FurbleEthernet.cpp:368-379`, `:464-472`), and the loss event comes from
  the same 120 s ip-lost timer. On waveshare-s3-eth a wired lease loss keeps the
  listener and `connected:true` for up to two minutes. Same defect class, wider
  than this PR: the follow-up is a wired sibling of `hasAssignedAddress()` that
  asks esp-netif for the Ethernet netif.
- A station that never held an address still logs "WiFi lost its IP address,
  waiting for DHCP" on each DHCP retry. esp-netif arms the ip-lost timer at
  every DHCP start (`components/esp_netif/lwip/esp_netif_lwip.c:1627`, and
  `:1529-1532` makes a second arm while it runs a no-op), so the first expiry
  posts the event with no address behind it. The line stays in this PR, because
  the handler's log is already reviewed and gating it changes what a support
  session reads. The follow-up is to capture the previous `g_GotIp` under
  `g_StateMutex` before clearing it and log only a real transition, leaving the
  cache clear and the worker wake unchanged, with a never-held-address test.
- No new task, no new start gate and no new setting. The poll cadence, the heap
  floors and the credential gate are unchanged.

## Evidence

ESP-IDF 5.5, the pinned framework package:

| Fact | Location |
| :--- | :--- |
| `IP_EVENT_STA_LOST_IP` means "station lost IP and the IP is reset to 0" | `components/esp_netif/include/esp_netif_types.h:100` |
| the default station netif posts that event | `components/esp_netif/include/esp_netif_defaults.h:51` |
| the ip-lost timer resets `ip_info` for a DHCP client and posts the event | `components/esp_netif/lwip/esp_netif_lwip.c:1506-1508` (reset) and `:1510-1516` (post) |
| the timer period is 120 s in the seven board configs; the six fragments do not set it | `CONFIG_ESP_NETIF_IP_LOST_TIMER_INTERVAL=120` |

Host coverage, `real-wifi-lifecycle` (`tests/host/wifi/real_wifi_test.cpp`),
which compiles the production `src/FurbleWiFi.cpp` against the existing WiFi
double:

- the lazy start now registers three handlers, pinned by the existing
  `event_handler_registrations` assertion;
- `GOT_IP` caches the address, and `hasAssignedAddress()` is true;
- `IP_EVENT_STA_LOST_IP` empties the cached address, and
  `hasAssignedAddress()` is false;
- the deferred NTP start that `GOT_IP` queued does not start SNTP after the
  loss;
- a live address with no event yet already answers true, which is what the
  cached answer could not do;
- a later `GOT_IP` restores the cache and the readiness answer;
- a deliberate stop followed by the loss event its own driver stop produces logs
  no warning, pinned by the `esp_log_warn_count` counter that
  `tests/host/wifi/stubs/esp_log.h` increments on every `ESP_LOGW`.

`tests/host/wifi/stubs/esp_netif.h` gained `esp_netif_is_netif_up()`, and the
test's fake address is now mutable, because esp-netif resets the address to zero
before it posts the loss. The station netif stays up across the loss, as it does
on the device. The double always returns true, so only the address half of the
query is tested: deleting the `esp_netif_is_netif_up()` check from
`hasAssignedAddress()` still passes. A mutable up flag in the double, with a
case where the netif is down while the address is set, is the follow-up.

Host coverage, `webui-handler` (`tests/host/webui_handler_test.cpp`), which runs
the production `src/FurbleWebUI.cpp`:

- the readiness gate is open while the double holds an address, closes when the
  address is lost, and reopens when it returns;
- `/api/status` reports `"connected":false` with an empty `ip` after the loss and
  the cached address again afterwards.

Mutation checks, all caught:

| Reverted behaviour | Result |
| :--- | :--- |
| handler clears `g_GotIp` but not the address | `FAIL: a lost IP kept the cached address` |
| readiness reads the cache instead of the netif | `FAIL: the WebUI readiness answer did not follow the live netif` |
| WebUI gate and status page read `WiFi::getStatus()` | three failures in `webui_handler_test` |
| the lost-IP gate drops `if (g_ConnectRequested)` | `FAIL: a deliberate stop still logged a lost IP`, exit 53; the same mutation passes the pre-change test, which is the hole this covers |

## Remaining disagreement between the surfaces

Recorded so the next reader does not rediscover them:

- `wifi status` prints the connected state with `ip: none` between the loss and
  the next lease, because `status_t.connected` tracks association and is
  deliberately not cleared. The WebUI answers `connected:false` for the same
  moment. The console exposes the distinction, the page answers one question.
- `MQTT::networkReady()` accepts any netif; the WebUI accepts the station netif
  or Ethernet. A third interface type would satisfy MQTT and not the WebUI. No
  supported profile creates one.
- Neither surface reacts to a lease change that keeps a valid address (a DHCP
  renewal): the address is still live, so no event is due and both stay ready.
- `/api/status` answers `connected` from the live netif and takes `ip` from the
  cache (`src/FurbleWebUI.cpp:1150-1152`), so between the address appearing and
  `GOT_IP` filling the cache the page sends `connected:true` with an empty `ip`,
  which the embedded page renders as " -42 dBm" (`src/FurbleWebUI.cpp:157`). The
  window is one event-handler hop wide. The fix is a live string sibling of
  `hasAssignedAddress()` that returns the address from the same query; the
  follow-up below implements it as `WiFi::assignedAddress()`.

## Docs

- `src/CLAUDE.md`: the `FurbleWiFi` and `FurbleWebUI` entries.
- `include/CLAUDE.md`: the `FurbleWiFi.h` entry for `hasAssignedAddress()`.
- `docs/webui.md`: what "WiFi has no address" means and why it is live.
- `plans/342-review-feedback.md`: the review record for this PR, including the
  follow-ups named above.

Plan number 342 follows the branch sequence; plans merged in this checkout stop
at 325 and 326-338 are in flight on other branches.

## Follow-up: one live answer for connected and ip

State: implemented on `fix/342-status-ip-race`, host coverage and docs
included. No hardware run, for the same reason as the original PR: the defect
and the fix are interface bookkeeping, and the host doubles drive the
production handler, the production WebUI and the production W5500 transport.
It closes review rows 3 to 6 of [342-review-feedback.md](342-review-feedback.md).

### Defects confirmed in code

- `/api/status` took `connected` from the live netif
  (`WiFi::hasAssignedAddress()`) and `ip` from the cache (`WiFi::getStatus().ip`),
  two reads of two sources. Between esp-netif writing the lease and the
  `GOT_IP` handler filling `g_Ip` the page sent `connected:true` with an empty
  `ip`. The new `webui-handler` case empties the cache while the live address
  is held and fails on the pre-fix `src/FurbleWebUI.cpp` with
  `FAIL: the status page sent connected:true with an empty ip before GOT_IP`.
- The wired half was a cache and two reads. `Ethernet::isConnected()` and
  `Ethernet::getIP()` returned the event-maintained `g_Connected` and `g_IP`,
  which only `IP_EVENT_ETH_LOST_IP` cleared, and that event waits for the
  120 s ip-lost timer. The WebUI and `/api/status` also called the two getters
  under separate lock acquisitions, so an `IP_LOST` between them gave the same
  connected-with-empty-ip pair. `WiFi`'s wired deferral (`wiredNetworkActive()`)
  read the same stale cache, so a wired lease loss held the station off for up
  to two minutes.
- The netif-up half of `hasAssignedAddress()` was untested: the double
  returned true unconditionally.
- "WiFi lost its IP address, waiting for DHCP" was logged on every DHCP retry
  with no address held.

### Fix

- `WiFi::assignedAddress()` replaces the body of `hasAssignedAddress()`: one
  `esp_netif_is_netif_up` plus `esp_netif_get_ip_info` read, formatted with
  `esp_ip4addr_ntoa`, empty when there is no lease. `hasAssignedAddress()` is
  now its inline wrapper, so the gate and the page cannot disagree. The
  simulator implements `assignedAddress()` from its fake station state.
- `/api/status` takes `ip` from that answer, falls back to `Ethernet::getIP()`
  on a wired build, and sets `connected` to `!ip.empty()`. The cached
  `WiFi::status_t` is read only for the RSSI.
- `Ethernet::Transport` gained `assignedAddress()`, the netif's live address,
  as an optional result. `EspEthTransport` answers it from the same two
  esp-netif calls, which are plain loads of the lwIP netif in the pinned SDK, so
  they are safe under the state lock. `Ethernet::getIP()` returns it while the
  events say link-up and connected, under `g_StateMutex`, and `isConnected()` is
  `!getIP().empty()`. The lock is what keeps the transport alive for the call:
  `stop()` clears `g_Transport` under it before stopping and freeing the
  transport. An engaged empty answer means the lease is gone. The default
  `nullopt` means the transport has no live source, and `getIP()` then answers
  from `g_IP`, the GOT_IP event cache, which also drives the network-up
  callback's change detection. That default is what keeps a downstream transport
  written against the callback alone source- and behaviour-compatible.
- The lost-IP handler captures the previous `g_GotIp` under `g_StateMutex` and
  logs only when an address was held. The cache clear and the worker wake are
  unchanged.

The public API did not grow on the Ethernet side: `getIP()` and
`isConnected()` keep their names and became one answer.

One behaviour change follows from that. `wiredNetworkActive()` in
`src/FurbleWiFi.cpp` reads `Ethernet::isConnected()`, so a DHCP NAK or an
expired wired lease now ends the station deferral on the next 5 s
`serviceWiredDeferral()` check instead of after `IP_LOST`. The station re-arms
its join, and `serviceConnectedWired()` hands the network back when the wire's
next lease arrives. A loss shorter than the 120 s timer used to be invisible to
the station, so a flapping DHCP server now costs one station join per real
lease loss. That is the intended direction: the node keeps a working network
instead of advertising a dead wired one.

`tools/stack_budget.json` gained an `indirect` rule for the new virtual call:
`Ethernet::getIP()` to `EspEthTransport::assignedAddress()`, the only
`Transport` the firmware links. Without it the walk stopped at `getIP()` and
reported a silent lower bound for `main`, `wifi` and `webui` on
waveshare-s3-eth. The rule is unscoped because every task that reaches
`getIP()` reaches the same implementation; the review proposed scoping it to
`wifi` and `webui`, which would have left `main` unresolved. The demangled
caller is `static std::string Furble::Ethernet::getIP()`, so the pattern is
anchored at the end only. The two unlabelled indirect sites the walk lists in
each `assignedAddress()` body are ROM `memset` longcalls (`l32r` then `callx8`
to `0x400011e8`) for the zeroed `info` and `ip[16]`; the call graph also
carries `memset` as a direct edge, so they need no rule.

### Tests

| Target | New case | Reverted behaviour | Result |
| :--- | :--- | :--- | :--- |
| `webui-handler` | cache empty, live address held | pre-fix `src/FurbleWebUI.cpp` | `FAIL: the status page sent connected:true with an empty ip before GOT_IP` |
| `ethernet-transport` | `MockEthNetif::setAddress("")` with no event | `getIP()`/`isConnected()` read the cache | `FAIL: a silent lease loss keeps Ethernet connected` |
| `boundary-ethernet-w5500` | netif address zeroed with no event, then netif down with an address | same | three `ETH FAIL` lines, including `a lost lease kept Ethernet connected until IP_LOST` |
| `real-wifi-lifecycle` | a second `LOST_IP` with no address held | log gated on `cleared` instead of `held` | `FAIL: a DHCP retry with no address held logged a lost IP` |
| `real-wifi-lifecycle` | `station_up = false` with an address | `esp_netif_is_netif_up` check removed | `FAIL: a down netif with an address read ready` |
| `webui-handler-eth` | wired-only node: live wired address, then a lease lost with no event | `getIP()` reads the cache | `FAIL: the network gate stayed open after a wired lease loss` and `FAIL: the status page kept a lost wired lease` |

`webui-handler-eth` builds the same `webui_handler_test.cpp` with
`FURBLE_ETHERNET=1` and links the production `src/FurbleEthernet.cpp` over
`MockEthNetif`, so the wired branches of `networkReady()` and `/api/status`
run. It asserts `"connected":true,"ip":"198.51.100.20","rssi":null` on a lease
and `"connected":false,"ip":""` after the silent loss. The W5500 boundary run
prints `eth.lease_lost_live connected=0 ip=empty before_event=1`, which
`run-boundary-conformance.sh`, `hw-boundary-waveshare-eth.txt` and the
`boundary.waveshare_eth` entry in `sim/coverage/hardware_quirks.json` now
require.

`real-wifi-lifecycle` also asserts `assignedAddress()` returns the live address
before `GOT_IP` fills the cache. The W5500 boundary double gained
`esp_netif_is_netif_up` and `esp_netif_get_ip_info` over a netif state that the
link and IP emitters move as esp-netif does, and `MockEthNetif` tracks its
address the same way (set on `GOT_IP`, cleared on link down, `IP_LOST` and
stop).

### Not included

The console `eth status` command from plan 349 needs speed and duplex through
`esp_eth_ioctl`, a new transport call, a console command and three doc
surfaces. It shares only `getIP()` with this change, so it stays in plan 349.

### Validation

- Host suite: `ctest` passes 238 of 238.
  `sh tools/run_sanitized_host_tests.sh --clean` passes 234 of 234 under ASan
  and UBSan.
- `sh sim/scripts/run-boundary-conformance.sh`: 29 of 31 pass. The two others,
  `boundary-platform-rail` and `boundary-platform-timed-wake`, report "Not
  Run" because the runner's `--target` list does not build them; it predates
  #493 and #533, which added them. Both pass in the full host build above.
  This gap is on master and is not changed here.
- `sim/scripts/run-e2e.sh sim/scenarios/e2e` on the StickS3 simulator: all 289
  scenarios pass. `sh sim/scripts/check-doc-tokens.sh` passes.
- `FURBLE_VERSION=dev FURBLE_TEST=0 pio run -e m5stick-s3` and
  `-e waveshare-s3-eth` build, and `tools/check_size_budget.py` passes both:
  m5stick-s3 flash 1,898,912, DRAM 46,800 of 48,128; waveshare-s3-eth flash
  1,561,440, DRAM 46,240 of 48,128. `tools/stack_budget.py --env
  waveshare-s3-eth` passes the three WebUI tasks. No sdkconfig changed.
- `python3 tools/pre_review.py --base origin/master` passes.

After the review round (stack rule, `webui-handler-eth`, the new token):

- `ctest` passes 239 of 239, the extra one being `webui-handler-eth`.
  `run_sanitized_host_tests.sh --clean` passes 235 of 235.
- `run-boundary-conformance.sh` is unchanged at 29 of 31, with the same two
  "Not Run" targets, and finds the `eth.lease_lost_live` token.
- `pio run -e waveshare-s3-eth` and `-e waveshare-s3-eth-debug` build.
  `check_size_budget.py` passes both: the debug image is flash 2,029,056,
  DRAM 55,360 of 56,320. `stack_budget.py` passes both with no unresolved
  `getIP()` site; with the rule removed from a manifest copy the debug walk
  lists one on each of `main`, `wifi` and `webui`. Worst cases are unchanged:
  debug `wifi` 3,760 of 4,352 and `webui` 3,920 of 4,352, release `wifi` 2,960
  and `webui` 3,056 of 4,096.

## Follow-up: legacy Ethernet transports

The fresh review at published head `93ec9d91` found that the new non-pure
default `Transport::assignedAddress()` returned an empty string. That kept an
out-of-tree transport compiling, but silently broke it: a transport that only
emits `GOT_IP` left `getIP()` empty forever, so `isConnected()`, the WebUI gate
and `/api/status` all read disconnected.

`assignedAddress()` now returns `std::optional<std::string>`. `nullopt`, the
default, means the transport has no live source and `getIP()` answers from the
`g_IP` event cache as before. An engaged result is authoritative: an empty
string is a real "no lease" from a live transport and never falls back to the
cache, so the stale-DHCP-lease fix is intact for `EspEthTransport`. The host
test drives a `LegacyTransport` that overrides nothing but `init/start/stop` and
checks connected plus address after `GOT_IP` and both cleared after `LINK_DOWN`.
With the fallback replaced by an empty result, `ethernet-transport` fails at
"a legacy transport is connected after GOT_IP".

The stack-budget explanation for the `getIP()` indirect call now says virtual,
not pure virtual.
