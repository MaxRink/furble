# 125 - Review feedback

The Copilot review of `78ea442c` on #559 left two active threads. The earlier
findings (the largest-block floor and the 30 s header text) are already fixed on
the published head and are kept here for context.

| # | Source | Finding | Resolution | Evidence |
| ---: | :--- | :--- | :--- | :--- |
| 1 | Copilot review, `src/FurbleOTABoot.cpp:131` (thread 4881646716) | The health probe carried only total free heap, so a fragmented heap could pass below the governor's RED largest-block floor. | Already fixed on the published head by `b7f48654`. `probes.largestBlock` is sampled and `evaluateBootHealth()` enforces `largestBlockFloor`; the host test covers a fragmented heap. | `src/FurbleOTABoot.cpp:158`, `src/FurbleOTA.cpp:120-123`, `tests/host/ota_state_machine_test.cpp:457-460` |
| 2 | Copilot review, `include/FurbleOTABoot.h:13` (thread 4881646787) | The header documented a 30 s validation window while `BootHealth::VALIDATION_WINDOW_MS` is 60 s. | Already fixed on the published head; the header now says 60 s. | `include/FurbleOTABoot.h:11-13`, `include/FurbleOTA.h:167` |
| 3 | Copilot review, `src/FurbleOTABoot.cpp:145` (thread 4908633111) | The control gate latched: once the heartbeat advanced after `arm()`, it stayed true even if the task later wedged, so a 20 s soak could mark the image valid without a working control loop. | Fixed. The seam keeps the time of the last observed heartbeat change and passes `controlReady` only when the age is within `BootHealth::CONTROL_PROGRESS_MAX_AGE_MS` (2 s, eight control idle ticks). `Control::connectInProgress()` exempts the bounded `Camera::connect()` attempt, and the reconnect-backoff sleep bumps the heartbeat per 100 ms slice, so only a real stall reads stale. A wedged task now waits and is rolled back at the 60 s deadline. | `include/FurbleOTA.h:172-185`, `src/FurbleOTABoot.cpp:133-160`, `include/FurbleControl.h:442-460`, `src/FurbleControl.cpp:537-547`, `tests/host/ota_state_machine_test.cpp:717-747` |
| 4 | Copilot review, `src/FurbleOTABoot.cpp:98` (thread 4908633146) | The failure scenario had no fallback, so it only proved a refused invalid mark; it never exercised an accepted mark followed by a restart, and the simulator slot model did not survive the reboot. | Fixed. The simulator OTA slot record is flash state, so it is now persisted to a sidecar beside the preferences store (`<FURBLE_SIM_PREFS>.ota`, or `FURBLE_SIM_OTA_STATE`) after every write, and a resumed boot restores it over the reapplied seed. `hw-ota-boot-health-valid-restart.txt` marks a healthy pending image valid, reboots through the real `restart` seam and asserts the same slot, no rollback and one commit after the reboot. | `sim/hardware_model.cpp:2137-2202`, `:3037-3059`, `:4225-4259`, `sim/scenarios/e2e/hw-ota-boot-health-valid-restart.txt`, `docs/sim.md:1443-1460` |

## Validation

- `ctest --test-dir .pio/host-build -R '^ota-state-machine$' --output-on-failure`
  passes 1 of 1 (Debug). The new cases pin the freshness boundary (exactly 2 s
  is recent, 2 s + 1 ms is stale, the age wraps across the 32-bit clock) and
  that a control gate wedged after an earlier beat waits at the soak and rolls
  back at the deadline.
- The simulator scenario runs through the production `src/FurbleOTABoot.cpp`
  and the OTA shim; see the run result recorded below.

## Simulator run

The simulator was built from this branch with the pinned M5GFX dependency tree
and LVGL 9.4.0 in the gitignored `managed_components/lvgl__lvgl` and
`sim/build`. `sim/build/furble-sim --script` on the four OTA scenarios exits 0:

- `hw-ota-boot-health-valid-restart.txt` (new): marks at 23 s, the `restart`
  step re-execs the simulator, and the resumed boot logs
  `ota_boot: running image is not pending verification` and asserts
  `boot.resumed yes`, `ota.slot ota_1`, `ota.rollback no`, `ota.commits 1`,
  `ota.rollbacks 0`.
- `hw-ota-boot-health-valid.txt`, `hw-ota-boot-health-heap-floor.txt`,
  `hw-ota-boot-health-factory.txt` and `hw-ota-slot-rollback.txt` still pass,
  so the sidecar did not change the existing model.

## Risks

- The 2 s freshness window is a policy value: it must stay above the longest
  non-connect block in a control pass. The known blocks are the 250 ms idle tick,
  the 100 ms backoff slice and the bounded connect attempt (exempted). A future
  synchronous call in `Control::task()` longer than 2 s must either move the
  heartbeat or be added to the exemption.
- The persisted slot record lives beside the preference store; a caller-selected
  store keeps its sidecar, as the RTC sidecar already does.
