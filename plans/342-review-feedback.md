# 342 - Review feedback

An independent review of `91d2d04b` returned PASS with seven non-blocking
findings on `fix/wifi-lost-ip` (#485). Two were cheap enough to close in the
same PR: the doc paragraph that the diff joined to the lease-loss text, and the
untested deliberate-stop gate. The other five are recorded here and in
[342-wifi-lost-ip.md](342-wifi-lost-ip.md), with the follow-up named for each.
Every row is either fixed with evidence or a recorded decision; none is left
open without a named next step.

| # | Source | Finding | Resolution | Evidence |
| ---: | :--- | :--- | :--- | :--- |
| 1 | Independent review | `docs/webui.md:196` carried "An out-of-memory start keeps the stored" at the end of the new plan 342 paragraph, so the sentence about the identity and a rejected certificate/key pair at `:197` read as part of the lease-loss paragraph, and that line was unwrapped at 114 characters. | Fixed. A new paragraph starts before the identity sentence, and its four lines wrap at 65 to 79 characters like the prose around them. | `docs/webui.md:198-201` |
| 2 | Independent review | The deliberate-stop gate at `src/FurbleWiFi.cpp:998` had no test: replacing `if (g_ConnectRequested)` passed both host tests, so the clause that keeps a `wifi disable` quiet was unguarded. | Fixed. `tests/host/wifi/stubs/esp_log.h` counts `ESP_LOGW` calls in `esp_log_warn_count`, and `real-wifi-lifecycle` snapshots the count, runs `disconnect(); loseIp();` and requires it flat. Mutation: with the gate replaced by `if (true)`, the new assertion fails `FAIL: a deliberate stop still logged a lost IP` and the test exits 53; the same mutation with the pre-change test still passes, which reproduces the finding. | `tests/host/wifi/stubs/esp_log.h:4-11`, `tests/host/wifi/real_wifi_test.cpp:514-526` |
| 3 | Independent review | The wired half of the gate is still a cache: `src/FurbleWebUI.cpp:495-497` reads `Ethernet::isConnected()` and `getIP()`, which only the `IP_EVENT_ETH_LOST_IP` handler updates, and that event comes from the same 120 s ip-lost timer. On waveshare-s3-eth a wired lease loss therefore keeps the listener and `connected:true` for up to two minutes. | Recorded, out of scope. Same defect class as the radio half, which this PR fixes only for the station netif. Follow-up: a live wired readiness answer that asks esp-netif for the Ethernet netif, with the same `hasAssignedAddress()` shape. Named in plan 342. | `src/FurbleEthernet.cpp:388-399`, `:484-492`, `src/FurbleWebUI.cpp:495-497`, `components/esp_netif/lwip/esp_netif_lwip.c:1483-1520` |
| 4 | Independent review | `/api/status` mixes a live boolean with a cached ip (`src/FurbleWebUI.cpp:1147-1152`), so between the address appearing and `GOT_IP` caching it the page can emit `connected:true` with an empty `ip`, which the embedded page renders as " -42 dBm" at `src/FurbleWebUI.cpp:157`. | Recorded. Transient, one event-handler hop wide, and gone as soon as `GOT_IP` fills the cache. Follow-up: a live string sibling of `hasAssignedAddress()`, so the `ip` field comes from the same query answer as the boolean. Named in plan 342. | `src/FurbleWebUI.cpp:1147-1152`, `:157`, `src/FurbleWiFi.cpp:1273-1290` |
| 5 | Independent review | Half the readiness query is untested: `esp_netif_is_netif_up` returns `true` unconditionally in the double (`tests/host/wifi/real_wifi_test.cpp:59-62`), so deleting that check from `hasAssignedAddress()` fails nothing. | Recorded. Only the non-zero-address half is covered. Follow-up: a mutable up flag in the double and a case where the netif is down while the address is still set. Named in plan 342. | `tests/host/wifi/stubs/esp_netif.h:12-13`, `tests/host/wifi/real_wifi_test.cpp:59-62`, `src/FurbleWiFi.cpp:1282-1289` |
| 6 | Independent review | A station that never held an address logs "WiFi lost its IP address" on every DHCP retry, because esp-netif arms the ip-lost timer at each DHCP start (`components/esp_netif/lwip/esp_netif_lwip.c:1627`). | Recorded. Decision for this PR: the warning line stays, because the handler's log is already through review and gating it changes what a support session reads. Follow-up, named in plan 342: capture the previous `g_GotIp` under `g_StateMutex` before clearing it and log only a real transition, leaving the cache clear and the worker wake unchanged, with a never-held-address test. | `components/esp_netif/lwip/esp_netif_lwip.c:1627`, `:1529-1532`, `:1498-1516`, `src/FurbleWiFi.cpp:992-1015` |
| 7 | Independent review | "every committed sdkconfig" overstated the period citation: seven board configs carry `CONFIG_ESP_NETIF_IP_LOST_TIMER_INTERVAL=120` and the six fragments do not. The plan also cited `esp_netif_lwip.c:1503-1516` for the reset block and the post. | Fixed. The plan now names the seven board files and says the six fragments do not set the symbol, and the evidence row splits the citation into `:1506-1508` for the `esp_netif_reset_ip_info()` block and `:1510-1516` for the post. The published commit message still says "every committed sdkconfig"; this file and the plan carry the corrected wording, because a pushed commit is immutable. | `plans/342-wifi-lost-ip.md:43-47`, `:137-138`, python scan of `sdkconfig.*` (7 board files set the symbol, 6 fragments do not), `components/esp_netif/lwip/esp_netif_lwip.c:1506-1508`, `:1510-1516` |

## Validation

`cmake --build /tmp/furble-host-build`, then
`ctest --test-dir /tmp/furble-host-build`, passes 196 of 196 host tests,
`sh tools/run_sanitized_host_tests.sh` passes 194 of 194 under AddressSanitizer
and UndefinedBehaviorSanitizer (the two ThreadSanitizer probes excluded), and
`clang-format 21 --dry-run --Werror` is clean on the changed C and C++ files.
`python3 tools/pre_review.py --base origin/master` passes its 10 gates and
`sh sim/scripts/check-doc-tokens.sh` passes, both after the rebase onto
`dc5be70f` that kept master's plan 328 index row.
`python3 tools/check_review_threads.py --repo MaxRink/furble --pr 485` reports
no unresolved review thread and every check green on the new head.

## Follow-up

Rows 3, 4, 5 and 6 are fixed on `fix/342-status-ip-race`. Row 3: the wired
answer is live (`Ethernet::getIP()` reads the transport's `assignedAddress()`).
Row 4: `/api/status` takes `connected` and `ip` from one live read. Row 5: the
WiFi double has a mutable `station_up` and a down-with-address case. Row 6: the
warning is gated on the previous `g_GotIp`. Evidence, including the reverted
behaviour each new case catches, is in
[342-wifi-lost-ip.md](342-wifi-lost-ip.md#follow-up-one-live-answer-for-connected-and-ip).

## Published-head follow-up

The review of published head `93ec9d91` left two findings:

| # | Source | Finding | Resolution | Evidence |
| ---: | :--- | :--- | :--- | :--- |
| 8 | Copilot review, thread 4908614767 | The non-pure default `assignedAddress()` returned an empty string, so an injected transport that only emits `GOT_IP` kept compiling but reported no address forever. | Fixed. `assignedAddress()` returns `std::optional<std::string>` defaulting to `nullopt`; `getIP()` uses the event cache only for that legacy result and trusts an engaged live answer, including an empty one. | `include/FurbleEthernet.h:35-48`, `src/FurbleEthernet.cpp:359-373`, `:544-557`, `tests/host/ethernet_test.cpp:21-41`, `:234-248` |
| 9 | Copilot review, thread 4908614841 | The stack-budget explanation called `assignedAddress()` a pure virtual call although it has a body. | Fixed. `tools/stack_budget.json:288` says virtual. | `tools/stack_budget.json:288` |

## Rebase onto 955d8fad

`fix/342-status-ip-race` was rebased onto master `955d8fad` (the CoreS3 port,
plan 393). The four commits applied with no conflict and content-identical:
`git range-diff c0080868..origin/pr-556 origin/master..HEAD` reports four
unchanged rows. That base inserted seven lines in `tools/stack_budget.json`
above the new indirect rule, so row 9 now cites
`tools/stack_budget.json:288`, the line that says virtual; every other
citation in plans 342 and the docs is unchanged, and the documentation
citation gate passes.

Verification on the rebased head:

- `cmake -S tests/host -B <build>` and `cmake --build <build>` are clean, and
  `ctest --test-dir <build> --output-on-failure` passes 240 of 240, one more
  than the 239 recorded above because master's `board-profile-cores3` joins
  the suite.
- The plan 342 host set (`ethernet-transport`, `boundary-ethernet-w5500`,
  `real-wifi-lifecycle`, `webui-handler`, `webui-handler-eth`,
  `wifi-policy-fuzz`) passes 6 of 6.
- `sh sim/scripts/run-boundary-conformance.sh` passes 31 of 31 and finds the
  `eth.lease_lost_live connected=0 ip=empty before_event=1` token.
- `FURBLE_VERSION=dev FURBLE_TEST=0 pio run -e m5stick-c` and
  `-e waveshare-s3-eth` both succeed. `tools/check_size_budget.py` passes both:
  m5stick-c flash 1,530,752 of 1,740,800 and DRAM 55,212 of 55,296;
  waveshare-s3-eth flash 1,561,728 of 6,291,456 and DRAM 46,240 of 48,128.
  `tools/stack_budget.py --env waveshare-s3-eth` passes every task with no
  unresolved `getIP()` site.
- `python3 tools/pre_review.py --base origin/master` passes 14 of 14 gates.
