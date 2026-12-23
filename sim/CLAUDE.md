# sim/ (host SDL simulator)

Host build of the furble UI over M5GFX/M5Unified SDL. Developer tool only.
CMake force-includes ESP and FreeRTOS shims only for C++ translation units;
C sources must compile without C++-only shim declarations.

The `ui.console.<field>` query reads fields emitted by the real UI
`consolePrint` path for simulator actions. It is query-only observability and
does not enable `FURBLE_CONSOLE` or certify workflow completion semaphores.

Power reports with an explicit reporting scenario freeze the selected model
before events; ordinary UI and fuzz runs retain the legacy profiler path.
Synthetic timer/UI work accounting remains relative simulator evidence, not a
callback timing measurement or hardware current calibration.
Simulator-only production policy is forbidden. Narrow `FURBLE_SIM` guards in
shipping sources are allowed only for observability, deterministic navigation
or input timing, or orderly host exit, and firmware builds must compile the
unchanged production path. The connection stack is now production: `src/FurbleControl.cpp`,
`lib/furble/Camera.cpp`, `CameraList.cpp`, `Scan.cpp`, `Device.cpp` and every
vendor class compile into the simulator over the shared MockNimBLE boundary
(`lib/testing/nimble`) and the virtual camera peers (`lib/testing/peer`). The
simulator substitutes for Control, Camera, CameraList and Scan are gone.

Current shared-source seams include `UI::simulatorHome`, `UI::simulatorBack`,
and the orderly exit check in `UI::task`; the seam inventory below is
authoritative.

The complete build, panel, scenario DSL, query, fault-injection, and
scenario-authoring reference is [docs/sim.md](../docs/sim.md). Keep this file
as the directory-local contract and keep the reference synchronized with the
tokens in `sim/driver.cpp`, `src/FurbleUI.cpp`, and the host fault harness.

Fatal diagnostics are observability only. The watchdog installs its fatal
handlers before simulator argument and scenario parsing, and registered
simulator threads receive a thread-local alternate signal stack. The handler
prints the current phase and scenario line when available, then re-raises the
signal. `backtrace` and symbol formatting are not formally async-signal-safe,
so the output is best effort and does not claim crash recovery or a root cause.

### Startup ordering

The simulator process sets its per-run preferences path before SDL setup and
before the simulator thread starts. Inside that thread, `Settings::init()` and
`Sim::applyScenarioSettings()` must precede `Platform::init()`. The platform
construction reads settings on firmware and is the consumer that this order
protects. `panelReady` remains after platform construction because SDL must not
traverse the M5GFX monitor list before the panel is registered.

The startup profiler remains after platform construction and panel publication
by design. Its call placement is unchanged, but settings initialization now
happens before the profiler starts. The profiler therefore does not claim to
include initial platform power configuration. Companion rig selection and
persisted Companion state are separate concerns and must not be combined with
this startup ordering contract.

### Orderly exit

LilyGO simulator builds set `FURBLE_SIM_SKIP_STATIC_DTORS=1` in `sim/build.sh`
(and `sim/main.cpp` derives it from the LilyGO board macro too). After the
orderly shutdown stops and joins every task, closes the panel, removes the
generated preferences and stops the watchdog, `main()` calls
`exitAfterOrderlyShutdown()`. That helper flushes stdio, calls
`__llvm_profile_write_file()` when `sim/build.sh` also defined
`FURBLE_SIM_COVERAGE=1` for a coverage build, and ends with `std::_Exit(exitCode)`.
This avoids the Linux `lgfx::Panel_sdl::~Panel_sdl()` crash in
`std::list::remove`, where M5GFX's function-static monitor list is destroyed
before the global LGFX device. Do not move firmware or cleanup work after that
call. Non-LilyGO builds keep the ordinary `return`, so ASan/LSan and the
`sim` coverage stacks retain their normal exit teardown; do not reuse the
LilyGO `_Exit` path for them without preserving that teardown explicitly.
`tests/test_sim_startup_order.py` pins the build macro, helper and ordering.

`Sim::setBoardProfile()` selects the `Board::profile()` row a scenario exercises
and is applied with the scenario settings, before platform construction,
because the platform and the GPS task read the row. `sim/FurblePlatformSim.cpp`
defines the strong form of the weak `furble_sim_board_profile` hook that
`src/FurbleBoard.cpp` declares under `FURBLE_SIM`, and firmware links the weak
default, so a run without the `board` seed keeps the detected board.

`sim/FurblePlatformSim.cpp` records the `IMU` and `FB_OUTPUT` values loaded at
the platform boundary as `boot_settings_imu` and `boot_settings_fb_output`.
These are query-only observations of boot inputs. The SDL platform still forces
`internal_imu` and `internal_spk` false in its M5 config, so the queries do not
certify physical M5 configuration.

- `Platform::getBatteryStatus()` in `sim/FurblePlatformSim.cpp` has the
  firmware body, gated per field by `Sim::hwGauge*()`. Those fold in the runtime
  `batteryPresent` state, unlike the board-static firmware capabilities, so a
  scenario that removes the battery reads every companion battery field as
  unknown. `seed battery_gauge voltage_only` models the T-Deck's GPIO4 2:1
  divider: with a battery present `hwGaugeVoltage()` is true while
  `hwGaugeLevel()`, `hwGaugeCurrent()` and `hwGaugeCharge()` are false, so
  `Platform::getBatteryCaps()` and `readBattery()` report voltage only and the
  Low battery and Auto off policies stay off. The T-Deck hardware row
  defaults to `voltage_only`; `sim/driver.cpp` accepts it beside `none`,
  `voltage`, `voltage_current`, `voltage_charge` and `four_level`, and
  `board-row-tdeck` asserts it. No scenario asserts those companion battery
  fields yet.
- `sim/main.cpp` initializes BLE with `Device::init(Control::savedTxPower())`,
  the same call as firmware `app_main()`.

## Parity inventory and seam rules

The simulator shares substantial production UI, GPS, settings, and power
policy, but the host BLE transport is virtual and the scheduler is not yet
equivalent to FreeRTOS. The following is the current seam inventory
and target boundary (a new seam needs a contract test and an entry here):

| Area | Shared production path | Narrow simulator seam and reason |
| --- | --- | --- |
| BLE discovery | Production `Scan` and `CameraList`, including advertisement matching and preferences-backed list persistence | `sim/BleSim.cpp` owns a virtual radio task that advertises the seeded virtual peers into the mock `NimBLEScan` and models the controller-owned discovery timer. Saved peers use the production catalog and shared-pointer identity; scans only populate transient results. Scan start responsiveness probing and the scan-end callback counter are `FURBLE_SIM` observability inside production `Scan`. |
| Display | `UI::setDisplayMode`, `wakeDisplay`, `sleepDisplay`, `displayFlush`, LVGL timers and task loop | M5GFX SDL is the panel/pixel sink. Display mode and flush accounting remain production methods; there is no simulator-only rotation or display-state implementation. |
| Input/navigation | LVGL event callbacks and menu handlers | `simulatorHome`, `simulatorBack`, and `simScenarioAction` are script entry points. `driverTick` runs in the UI task's locked phase, so actions and physical-input shims share LVGL ownership; direct page/focus selection is limited to deterministic setup or input timing SDL cannot reproduce. |
| Host mutex visibility | Production lock discipline is unchanged: `Camera::m_Mutex` is acquired and released at exactly the same points | `Furble::connect_mutex_t` is `std::mutex` everywhere except a `FURBLE_SIM` build, where `Sim::SchedulerMutex` reserves ownership for one waiter and publishes that waiter before wake. Selection follows task priority then wait order, so host wake timing cannot create an extra virtual disconnect slice (issue #279). This models wake order, not FreeRTOS mutex priority inheritance, which remains unsupported. |
| Camera links | Production `Control`, `Camera`, `CameraList` and every vendor class, over MockNimBLE | `sim/BleSim.cpp` registers the virtual peers a scenario seeds and injects faults at the transport only (`mockDropLink`, `setConnectShouldFail`, peer standby drop, withheld registration). `Control::simDropActiveLink()` is defined there and severs the real link; it no longer overrides any control state. A FauxNY camera has no radio, so `Camera::resetConnectionState()` stands in for its link loss. Pairing scenarios substitute only the controller prompt through `Camera::hostSetPairingRequest()` and read injected answers from MockNimBLE. `ble.peer.<n>.writes` and `ble.peer.<n>.last_write` read the peer's own `writes()` journal, one template reader over the vendor payload fields, so a scenario asserts the far end of a shutter, focus or handshake path without the driver knowing vendor layouts. |
| GPS/UART | Production parser, configuration, retry and power-lock logic, including UBX detection and the UBX backend | Fake UART/receiver is the lowest host-device boundary; replies and faults are injected as bytes/events on a worker thread. `seed gps_model` picks the CASIC model, the virtual u-blox M10 (`sim/ubx_m10.{h,cpp}`, host-tested in `gps-ubx-m10`), the virtual Quectel and Unicore text parts (`sim/vendor_gnss.{h,cpp}`, host-tested in `gps-text-sim`) or an NMEA-only receiver. The text models answer `$PAIR001` with every result code and `$OK` or `$FAIL` like the documents, come back from a rail cut with what they saved and nothing else, count each `PAIR066` reboot (`text.reboots`) and each cut inside a `$CFGSAVE`'s second (`text.early_cuts`), apply the LC29H tables when the Quectel version string names one, start the Unicore mask at the dual-frequency `h55155`, answer a `$CFGSYS` read with the mask and a `$CFGNAV` read with the rates, each followed by an `$OK`, answer the Quectel `PAIR051` and `PAIR067` getters, take the `gps-text-mute`, `-unmute`, `-deaf`, `-hear`, `-reboot` and `-swap` actions (`furble_sim_text_action()`), come back from a `$RESET` with what they saved, and expose the documented gaps through `seed gps_quectel_no_fix_rate`, `gps_quectel_no_search_mode`, `gps_unicore_no_flash` and `gps_unicore_silent`, two undocumented fault models through `gps_quectel_qzss_stuck` and `gps_unicore_save_drops_sys`, and `seed gps_quectel_lc76g` reports an LC76G version string so the Q76 tables apply. A scenario reads them through the `text.` query keys. `seed gps_uart_install fail` makes the fake `uart_driver_install()` return `ESP_FAIL` and write no queue handle, which covers the firmware's no-driver boot. The board has one switched EXT 5 V output, so `sim/hardware_model.cpp` owns it: `Platform::setRail(GPS)` asks the model as the GPS holder and returns the model's read-back, and the fake receiver follows that answer instead of deciding it. `GPS::setRailPower()` is the firmware path unchanged. The simulator's `Platform` runs the production rail ownership unchanged (`RailAccount` from `include/FurbleRail.h`): `railAcquire`/`railRelease`/`railHolders`, the last-holder cut and the refused cut, over the same model, and its read-back is what the fake receiver follows. `seed rail_supply` selects the modelled M5PM1 `PWR_SRC` answer (`battery`, `usb`, `port`, `unknown` or `unreadable`) so the output-mode interlock from `include/FurblePlatformPolicy.h` can refuse an enable. `sim/shim/FurbleIR.h` holds `RailHolder::IR` for `seed ir_burst_ms` virtual milliseconds per `action ir-fire`, which models ownership, not the RMT waveform. `rail.state`, `rail.holders`, `rail.refusals`, `rail.supply`, `rail.interlock`, `rail.cuts_refused` and `rail.enables_refused` expose the shared output. |
| Power/display hardware | Production policy and lock ownership | M5PM1, ESP-IDF power, timer, random, NVS, sleep, flash and system calls are host implementations. Observable state is exposed through `platform_state` rather than replacing policy code. `Platform::powerOff()` keeps recording the request and returns the modelled outcome. The IP5306 row is accepted and deferred, not refused: the model releases the boost keep-on bit exactly as the vendor path does and the 45 mA light-load cut then removes the rail on the virtual clock, which is `plans/354` finding 2. `Platform::canTurnDisplayOff()` answers from that modelled bit, `Platform::setDisplayOff()` is the panel input, and the window decodes `REG_SYS_CTL2` bits 3:2 through `include/FurbleIP5306.h`, so it runs the 64 s the vendor block writes. `Platform::getBatteryCapacity()` reads `Board::profile()`, not a fixed figure. |
| Board identity | `Board::profile()` and `profileFor(m5::board_t)` | The simulator compiles one M5GFX panel class and the SDL panel always reports its own board, so `M5.getBoard()` cannot name the board under test. `Board::profile()` asks the weak `furble_sim_board_profile()` hook, which the simulator answers from `Sim::setBoardProfile()`; `sim/driver.cpp` seeds it from `hw_profile` and `seed board` overrides it. `waveshare-s3-eth` maps to `board_M5StampS3`, the identity M5Unified detects there (#500, plans/349), and `headless-s3` to `board_unknown`. Firmware builds keep the weak default and the unchanged `M5.getBoard()` path, and `hw_profile` is a model selector rather than a build. |
| IMU motion engines | Production `IMU::MotionSource`, backend selection, the software fallback and every consumer | The BMI270 and MPU6886 engines are register programming against a bus the host does not have. `sim/FurbleIMUSim.cpp` supplies a virtual backend per chip, driven by the same `Sim::imuGetAccel` surface the software backend reads, and `seed imu_chip` decides which chip the modelled board carries. The decision itself is `sim/imu_motion_model.h`, which models the per-axis slope threshold and event semantics only, and which a host test drives directly. Its thresholds are the counts the firmware writes converted by `include/FurbleIMUMotionScale.h`, never a hand copied g value: the BMI270 has two of them, 83.0 mg for any-motion and 70.3 mg for no-motion, because a slope between the two restarts the chip's quiet counter without reporting anything. The MPU6886 has one, 64 mg under an assumed 4 mg count, because that part has no no-motion engine. The register encoding is covered by `tests/host/imu_motion_encoding_test.cpp` and the modelled sensitivity by `tests/host/imu_motion_scale_test.cpp`, not by a scenario. This does not certify the physical MPU6886 interrupt path or its clear-on-read race. |
| IMU bus visibility | Production lock discipline is unchanged: the engines, the spirit level, the IMU live page and the console probe all take the same lock at the same points | `Furble::imu_mutex_t` is `std::mutex` everywhere except a `FURBLE_SIM` build, where it is `Sim::SchedulerMutex`, the same reason and pattern as `connect_mutex_t`: a task waiting on the IMU bus stops being runnable instead of being timed out by the host-clock deadlock breaker (issue #279). || Scan callback wait visibility | Production `Scan::stop()` still waits for an in-flight custom callback at the same point | `Furble::scan_condition_t` is `std::condition_variable` everywhere except a `FURBLE_SIM` build, where it is `Sim::SchedulerConditionVariable`. A waiter stops being runnable, so the radio task that must finish the callback gets the turn. As a plain condition variable it kept the control task runnable and holding the turn until the 2 s host stall breaker parked it, and a parked task runs outside the turn, so a loaded host let a cancel burn its 30 s cap (issue #289). A notify releases waiters but does not preempt the notifier, because the notifier still holds the lock the waiter must take and priority inheritance is not modeled. `tests/test_sim_wait_visibility.py` rejects a production condition variable that is neither sim-only nor aliased this way. `FURBLE_SIM_SCHED_TRACE=1` prints the task table and backtrace whenever the scheduler stops waiting for a task, which is how this wait was found. |
| Optional hardware | Production capability checks and menu paths | IR, feedback and SD shims report an env-selected capability because no host GPIO/SD/audio device exists. They do not bypass UI or persistence handlers. The SD shim's `powerOff()` reports a settled handshake because the simulator runs no writer task, which is the same answer the production code gives a board with no slot. The linked host-boundary suite compiles the production IR, SD and feedback drivers against peripheral doubles; see `sim/scripts/run-boundary-conformance.sh`. |
| Build-time observations | Production behavior is unchanged | `FURBLE_SIM` adds profiler counters, query-only state, the UI-task switch registry, click-streak input injection, the scan-start probe, and the post-`lv_task_handler` `fuzzCycleComplete` seam. The dependency-free `fuzz_machine` owns fuzzer phase/cadence state and counters; these are observability/input seams, not alternate policy. Plan 158 now covers retained task lifecycle records and delete-other quiescence. The cooperative simulator unwind is safer than abrupt cleanup but is not FreeRTOS cleanup parity; production Companion remains blocked pending worker-owned shutdown. Scheduler priority, boundary preemption, same-tick dispatch, and queue ownership are modeled at simulator scheduler boundaries; instruction-level preemption, core affinity, and CPU-time accounting remain unsupported. |
| Internal heap | Production gates (`WebUIMemory::supervisorGate`/`serverGate`), the board's heap abort policy and log formats | `sim/heap_model.cpp` carries a seeded internal free/largest pair when a scenario asks for one. After the seed, the WebUI supervisor, WebUI HTTPS task, MQTT owner and esp-mqtt client are charged explicitly. One UI timer period (1 s) after the production `UI_FIRST_FRAME` boot mark, once no LVGL animation runs, `sim/heap_count.cpp` also charges every device allocation. Allocations made from UI construction until then are baseline blocks: uncharged, but refunded if freed later. It charges the replaced global `operator new`/`delete`, LVGL's C library allocator (compiled against `furble_sim_fw_malloc`), every device task stack and every queue at its 84-byte control block plus storage, each with the TLSF header and poisoning overhead of the pinned ESP-IDF. Default `malloc` follows `heap_caps_malloc_default`: internal up to `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL`, PSRAM above it, then either pool. `heap_caps_malloc_prefer` checks each caps set's pool before charging it and aborts only when none fits, as ESP-IDF does; `MALLOC_CAP_DEFAULT` without the PSRAM bit charges the internal pool first and PSRAM second, the priority order of `components/heap/port/esp32s3/memory_layout.c` in the pinned SDK, and the `heap_caps_get_*` queries aggregate the same way (`free` and `minimum` sum the matching pools, `largest` takes the maximum). `heap_caps_get_free_size()` matches through `get_ored_caps()` (`heap_caps.c:73`), so the ESP32-S3 PSRAM heap's first-slot `MALLOC_CAP_SPIRAM | MALLOC_CAP_DEFAULT` (`esp_psram.c:470`) makes a `MALLOC_CAP_DEFAULT` query sum both pools on the device too; the model reaches that answer from the priority table, not from the OR. It over-reports three ways. `MALLOC_CAP_RETENTION` is DIRAM only on the device (`components/heap/port/esp32s3/memory_layout.c:45`), and the model returns its whole merged internal pool, so it adds the DRAM and RTC share. `MALLOC_CAP_RTCRAM` is a separate 8 KiB region and type row (`memory_layout.c:66`, `:106`), so the device answers with the RTC fast-memory free size and the model answers with the merged internal pool, which holds none of it. A set no heap carries returns zero on the device and resolves to a pool here: `MALLOC_CAP_SPIRAM` with `MALLOC_CAP_INTERNAL`, `MALLOC_CAP_TCM`, `MALLOC_CAP_IRAM_8BIT`, `MALLOC_CAP_CACHE_ALIGNED`, `MALLOC_CAP_DMA_DESC_AHB`, `MALLOC_CAP_DMA_DESC_AXI`, `MALLOC_CAP_INVALID`, `MALLOC_CAP_PID2` to `MALLOC_CAP_PID7`, and `MALLOC_CAP_EXEC`, whose only carrier is the IRAM type row and whose one IRAM region the MEMPROT build omits (`memory_layout.c:85`). No caller uses any of them today. `heap_caps_calloc` composes through `heap_caps_malloc` and zeroes the block, so the charge, the caps filtering and the abort policy are the malloc ones; an overflowing block count reports the wrapped total through the failed-alloc hook, as `heap_caps_calloc_base` does. `heap_caps_realloc` allocates, copies and frees, because the model has no in-place growth: the new block is charged before the old one is refunded, and a failure leaves the old block valid. `heap_caps_get_info` fills `multi_heap_info_t` under one lock, but resolves one pool per query from the SPIRAM bit where the getters above sum every matching pool, so a `MALLOC_CAP_8BIT` or `MALLOC_CAP_DEFAULT` info read reports the internal pool alone, while its `minimum_free_bytes` is the watermark of the pool the query resolved, the PSRAM one for a `MALLOC_CAP_SPIRAM` read; `allocated_blocks` counts the blocks the model charged (two per task) and `free_blocks` is one for a non-empty pool, because the model carries no fragmentation. `heap_caps_zalloc` is still absent from the shim; no firmware source calls it. A PSRAM task stack requested while PSRAM is absent or failed records the allocation failure like the pool-exhaustion branch beside it, so the board abort policy runs instead of a `pdFAIL` fallback the device cannot reach. An allocation counts when it runs on a device task thread outside a `HostAllocScope`. Every sim function that production code calls, and every lock in the heap model and power profiler, enters a host scope; add one to any new `FURBLE_SIM` hook that allocates. Host sizes are 64-bit, so pointer-heavy objects are counted at up to twice their device size: the count is an upper bound. Object sizes also differ between macOS libc++ and Linux libstdc++: the NimBLE mock client a camera connect keeps is 24 bytes larger on Linux, so `hw-memory-webui-first-boot.txt` accepts both figures after its connect. That scenario pins the shipped physical-button layout with `seed no_touch true`: the layout's Main page navigation indicators are cached at boot and not redrawn after the session's image cache drop, so its post-disconnect figures are 480 bytes above the touch layout's. Test-double bookkeeping, such as the NimBLE mock's IO capability record, runs in a host scope and is not charged. A modelled allocation failure aborts with status 3 and a panic crash record, as `CONFIG_HEAP_ABORT_WHEN_ALLOCATION_FAILS` does on every board, so firmware NULL fallbacks are never certified. `sim/webui_memory_model.cpp` runs the production WebUI gate but not the HTTPS server, identity generation or TLS. It logs the production fail-closed sentence. The model does not claim fragmentation parity. |
| Board configuration | Production `#if defined(CONFIG_*)` memory branches | `tools/gen_sim_sdkconfig.py` writes the memory-relevant sdkconfig subset of the modelled board into `sdkconfig_sim.h`, which the build force-includes into firmware and simulator sources only. Target identity (`CONFIG_IDF_TARGET_*`) stays out because M5GFX and M5Unified key on it. |
| Crash record | `include/FurbleCrashRecord.h`, `include/FurbleCrashLog.h`, the panic-safe RTC writer and the console `crash` command | `sim/CrashLogSim.cpp` stores the same record in a sidecar next to `FURBLE_SIM_PREFS` so the real `restart` path can prove one-shot reporting. It is host persistence, not an RTC claim; production writes only RTC memory. |
| OTA boot health | `src/FurbleOTABoot.cpp` and the `OTA::BootMonitor` policy, armed by `sim/main.cpp` as `app_main()` does and serviced by the production `UI::task` loop | `sim/shim/esp_ota_ops.h` answers the four app_update calls from the OTA slot model in `sim/hardware_model.cpp` with the pinned IDF return codes. `seed ota_boot` selects the slot read; `ota.commits`, `ota.rollbacks` and `ota.marks_refused` observe the marks. The slot record is flash, so it is persisted to `<FURBLE_SIM_PREFS>.ota` (or `FURBLE_SIM_OTA_STATE`) and restored over the reapplied seed on a resumed boot; `boot.resumed` reports the reboot. The bootloader's own NEW to PENDING_VERIFY to ABORTED transitions stay with the scripted `ota-update`/`ota-rollback` actions. `tests/host/ota_state_machine_test.cpp` is the contract test of the policy. |
| Battery-backed RTC | `TimeKeeper`'s RTC sample and the intervalometer `trustedWallClock()` gate | The host has no I2C bus, so `M5GFX`'s stub fails `M5.Rtc.begin()` and no production board path can see a chip. `sim/hardware_model.cpp` owns a modelled calendar (`rtc_model` `off`/`unbacked`/`backed`, `rtc_epoch`, `rtc_clock_lost`) and `sim/wall_clock.cpp` presents it through `TimeKeeper`'s simulator weak hooks (`furble_sim_rtc_*`, plus the existing system clock hooks) and through `std::time()`. The firmware build is untouched and still reads `M5.Rtc`; the `FURBLE_SIM` branches in `src/FurbleTimeKeeper.cpp` are the seam. The reading lives in `<FURBLE_SIM_PREFS>.rtc` (or `FURBLE_SIM_RTC_STATE`), advances by the sleep interval in `Platform::powerOffUntil()`, survives `restart`, and is discarded on a cold boot. `M5.Rtc` itself, its register encoding and its alarm IRQ are not exercised by the host. The RTC-domain running clock is a second model in the same file: a chip reading at boot or a `hwSetSystemTime()` write, ticking with the virtual clock, and the single value `std::time()`, `furble_sim_system_time_us()` and `resume_fixture` wake times all read. It is boot-scoped, so the retained soft-reset clock stays a host-test claim. The timed-wake clock record is the production `TimeKeeper` record, written by the `Platform::powerOffUntil()` double beside the wake marker and adopted when that marker verifies; only its storage is modelled, because the host has no M5PM1 RTC buffer. |

### Hardware identity status

The acceptance target is 100 percent identical observable behavior for every
firmware state that can be represented on the host. That requires the same
production state machines, event ordering, timeout semantics, cancellation and
ownership rules, boot order, board configuration, and power policy. A passing
scenario against a fake Control implementation is not evidence of that target.

Plan 158 first makes host deadlines and teardown orderly: one virtual clock for
FreeRTOS delays, queue deadlines, and esp_timer callbacks, joinable tasks,
explicit stop and wake, and no process termination from worker threads. Timer
callbacks use one serialized dispatch boundary and enforce active-state API
errors. Equal timer deadlines preserve arm order, and a callback can cancel a
second due timer or delete itself. On exit, companion-rig socket workers join
first, then tasks and the timer dispatcher join, and only then may the rig
service owning timer callback arguments be destroyed. Same-tick task ordering and FreeRTOS
priority are now deterministic at simulator scheduler boundaries. Deadline
waiters are released in one virtual-time batch. Queue wakes select exactly one
waiter by priority, then FIFO tie-break;
timed waits latch their outcome at the deadline. Queue deletion defers
reclamation until active queue users drain, including task-owned deletion.
The esp_timer dispatcher is modeled as a serialized ESP-IDF 5.5.3
`ESP_TASK_TIMER_PRIO` timer service task (`configMAX_PRIORITIES - 3`, normally
22) and enters the same scheduler gate before invoking a callback. Due timer
and FreeRTOS wait sources are batched before the first dispatch. Zero-tick
delays yield through the priority gate. Instruction-level preemption, core
affinity, mutex priority inheritance, and CPU-time accounting remain unsupported and must
not be described as parity-complete. Task notifications use one counter per
task: `xTaskNotifyGive` increments and wakes a blocked owner, while
`ulTaskNotifyTake` clears or decrements that counter and observes virtual-clock
timeouts and cooperative shutdown.
Plan 161 completed that slice: the connection fakes are gone and the production
sources run against MockNimBLE peers. One modeled-link gap remains on this
boundary and must not be described as closed. A link severed without its GAP
disconnect event (`action ble-kill`) leaves `Camera::isConnected()` true, so the
liveness invariant cannot see that class of false-connected. Peripheral models
and current tables require board calibration and differential traces against
hardware. Physical radio timing,
analog current, sensor noise, and unavailable peripherals are irreducible
boundaries; each must be measured, bounded, and an explicit release gate, not
silently treated as identical.

The simulator power profiler is likewise only relative evidence. It integrates
raw virtual-clock durations, exposes the durations used by each energy
component in `energy.accounting_inputs`, and records the selected model source and digest;
missing or malformed selected input fails closed. That provenance fix does not
close the outstanding power gates: scheduler/timer callback and queue-wake
costs, peripheral and effective-brightness rails, negotiated BLE airtime, and
GPS rail/cold-start/UART/standby behavior all require differential traces on
the corresponding hardware. Do not describe the power model as 100% physical
parity or attach a quantitative accuracy claim until those measurements,
electrical boundaries, and tolerances are recorded.

Plan 159 defines camera peer certification. Virtual peers may import pinned
behavior from common GitHub implementations and official documentation, but
only exact capture-backed model and firmware fields can produce a certified
result. Inferred, synthetic, missing, or conflicting behavior must return
`UNCERTIFIED` rather than a plausible compatibility pass.

`FURBLE_SIM` conditionals in shared sources are audited at each release:
`FauxNY.h` and `FauxNY.cpp` (the geotag the simulated camera last received,
recorded so a scenario can assert the far end of the production GPS to camera
path rather than inferring it from the GPS page; the send path itself is
unchanged), `FurbleBootScreen.cpp` (wall-clock boot padding), `FurbleControl.h`
and
`FurbleControl.cpp` (link-drop declaration, the debug state snapshot the console
also uses, and the camera-command counter), `lib/furble/Scan.h` and `Scan.cpp`
(scan-start probe and scan-end callback counter), `FurbleGPS.cpp` (state/timer
profiling, the status reader hold seam and the serial read and duty request
busy marker behind `gps.duty_settled`), `FurblePlatform.h` (watchdog query
friend), `FurblePower.cpp` (power-lock owner assertions), and `FurbleUI.cpp`/`FurbleUI.h` (profiling,
queries, deterministic input, simulator encoder long-press/repeat timing,
scan-start probe,
disconnect count, and scripted actions). `FurbleUIAudit` is enabled for the
simulator and console alike. `FURBLE_SIM_*` environment variables select only
host capabilities, captures, preferences, themes, text size, sanitizers, and
build output; they are not firmware settings.

The DSL verbs are implemented in `sim/driver.cpp`: `wait`/`stall`, key/button
input, capture, UART faults, GPS restart, home/back, actions, queries/asserts,
and exit. Every action must either dispatch a real LVGL/control handler or be
listed above as a lowest-level hardware/event injection. In particular, scan
delivery is asynchronous and drained by the UI task, while display mode uses
the real `UI::setDisplayMode` path. The distinct-row and watchdog scenarios
are parity contract tests; a same-tick fake or worker-side `CameraList` edit is
a regression.

## Build entry points

The CMake simulator force-includes ESP and FreeRTOS shims only for C++
translation units. C sources, including generated C icon sources, must compile
without C++-only shim declarations.

The simulator Preferences adapter is a checked file-backed NVS substitute:
missing storage is an unset store, while empty, truncated, malformed, or
unreadable storage is an error. Mutations commit through a temporary file and
roll back the in-memory value when directory, write, close, or rename fails.
The `actualPreferencesSim` host target and its CTest cases cover these states,
including empty strings and failed-save rollback.

- `sim/build.sh`: the verified direct-clang path on macOS. Its incremental
  check is `make -q` over the compiler depfile and first verifies that the
  depfile target exactly matches the current object path. A depfile from a
  different relative/absolute build-directory spelling is therefore a cache
  miss. The prerequisite check compares whole-second timestamps, so an edit
  landing in the same second as the object it should invalidate is missed.
  Touch the file again or remove the object if a rebuild looks like it skipped
  a change you just made. Run
  `python3 tools/gen_lv_conf.py sdkconfig.m5stick-s3 sim/lv_conf.h` first if
  the sdkconfig changed. Each object has a compiler-generated `.d` depfile, so
  project-header edits rebuild only their dependents; `make -q` evaluates the
  depfile and the old source-only timestamp shortcut is not used. The
  `build-flags` stamp also records the absolute firmware root, dependency root
  and LVGL root (the latter two are canonicalized after validation); sharing a
  build directory across source/dependency trees therefore drops stale objects
  even when their depfiles and mtimes appear current.
- `sim/scripts/test-build-deps.sh`: builds a complete simulator, touches
  `include/FurbleGPS.h`, proves a source-root cache stamp mismatch discards
  stale objects, proves a relative/absolute depfile target mismatch rebuilds,
  and proves GPS dependents rebuild while an unrelated source stays cached. It
  changes only the recorded source root in a generated stamp to verify that
  identity change also discards stale objects. It requires the same dependency
  overrides as `sim/build.sh`.
- `sim/scripts/run-env-order.sh`: on Linux, compiles a small `LD_PRELOAD`
  interposer and runs the fresh and restart scenarios against the current
  binary. The named targets reject one Furble `setenv` or `unsetenv` after SDL
  initialization; the `growth` target rejects any variable added by `setenv`
  or `putenv`, any `unsetenv`, and `clearenv`, from any caller. A small SDL
  self-test program must trip it first, once each for `setenv`, `putenv` with
  and without a value, `clearenv` and a 300-byte new name, and must pass a
  replacement of an existing 300-byte name. The sim-e2e S3 job runs it. With
  `FURBLE_SIM_ENV_GUARD_OLD_BIN` it also expects the pre-fix binary to trip
  each named target.
- Never grow the process environment while SDL is live. glibc's getenv walks
  `environ` without a lock, the SDL main loop calls it thousands of times a
  second, and a setenv that adds a variable frees the array under that walk.
  This is the issue #283 restart SIGSEGV class. Replacing an existing variable
  is safe. Production Timezone's boot `setenv("TZ")` runs after `SDL_Init` but
  before `panelReady` releases the main loop, so it is ordered before any loop
  getenv and was not a live race. `main()` creates `TZ` first so every `TZ`
  write is a replace, and the guard enforces the stricter rule: no growth after
  `SDL_Init`.
- `sim/CMakeLists.txt`: the CMake path for machines with CMake installed.
  Forced C++ platform shim includes apply only to C++ sources. Generated C
  icon sources must compile as C without the C++ FreeRTOS header.
- `sim/platformio.ini`: planned `platform = native` environment for networked
  developer machines.
- The modeled panels are the 80x160 `FURBLE_M5STICKC` / `board_M5StickC`, the
  135x240 `FURBLE_M5STICKS3` / `board_M5StickS3`, the 320x240
  `FURBLE_M5COREX` / `board_M5Stack`, the 320x240 `FURBLE_LILYGO_TDECK`, the
  410x502 `FURBLE_LILYGO_TWATCH_ULTRA` and the 128x64
  `FURBLE_LILYGO_TBEAM_SUPREME`, with the three LilyGO panels all on the
  display-less `board_M5StampS3` M5GFX mapping.
- Visible interactive runs create a simulator-only on-screen button window
  (`sim/ui_buttons.cpp`) on the SDL main thread after the panel exists. It
  draws a top-view device outline: Sticks put B on the top edge, A on the
  front edge and PWR on the left; Cores put A/B/C on the front edge. Clicks
  drive the same emulated GPIOs as the keyboard letters (39/38/36 or
  39/38/37). The scenario `btn` verb is a separate UI-task injection through
  `UI::simPressButton` and does not use these pins. `btn-hold NAME MS` is the
  timed-hold counterpart: it samples the same LVGL input device every 20 ms
  for a virtual duration, so a scenario can prove the repeat threshold. The
  window is borderless, placed left of the panel, then below or above it, with
  the right side last, flush against the panel and without overlapping it or
  its button-position overlays. A true single SDL window is blocked on M5GFX:
  `Panel_sdl` owns its window and renderer privately in the protected
  `monitor` member and SDL2 has no window-parenting API. The control strip is
  height-matched to the panel instead, including a top inset equal to the
  panel title bar; the two outer rectangles share a top and bottom edge and
  read as one unit, while the panel keeps its own title bar.
  It is skipped under `SDL_VIDEODRIVER=dummy`/`offscreen`, for every script and
  fuzz run, and with `FURBLE_SIM_BUTTONS=0`; a failed window or renderer
  creation is a warning, not a run failure. While it exists, `sim/driver.cpp`
  keeps LVGL activity alive so an idle interactive session does not dim or
  sleep between clicks; interactive runs pace `vTaskDelay` with wall time, and
  scripted runs still exercise the real inactivity path. One click is one
  debounced press/release, a down/up pair that lands in one UI tick is held for
  at least 30 ms so the firmware pin debounce still sees it, and a left-button
  up anywhere, a drag out of the
  window, focus loss, capture loss or close releases the GPIO so it cannot
  latch. The event filter records actions in a small queue and the SDL main
  thread applies them in its tick, because SDL2 can invoke the filter on the
  thread that pushes an event; the filter never touches the draw state. Under
  `FURBLE_SIM`, `UI::initInputDevices` sets each encoder indev's long-press
  time to 1000 ms and repeat interval to 250 ms, so a click is one
  press/release and repeats begin only after about one second of holding.
- Keep the firmware source list in `sim/build.sh` and `sim/CMakeLists.txt` in
  sync. Both carry a note. `src/FurbleMQTT.cpp` is named directly in the CMake list so the static
  inventory checker sees the guarded shell-build entry; its translation unit
  is empty unless `FURBLE_MQTT` is enabled.
- Platform timed power-off returns a boolean: the simulator and firmware must
  report setup failure without consuming a persisted intervalometer resume.
- Console-only firmware modules that have no simulator behavior still get a
  no-capability shadow in `sim/shim`, such as `FurbleBtDebug.h`.
- `sim/shim` comes before `include/` on the simulator's include path, so
  `src/FurbleUI.cpp` compiles against `sim/shim/FurbleFeedback.h`, not
  `include/FurbleFeedback.h`. Every `Feedback` method the UI calls must exist in
  that shim, or the simulator stops compiling while the firmware build and the
  host tests stay green. `setTimerPathActive()` was missed once that way and
  only the simulator compile database caught it. A shim method that changes
  nothing gets a body that names the reason, not a comment above a missing
  declaration.
- `sim/shim/M5PM1.h` models IRQ Status 1 and 2 as latches and reports the
  aggregated IRQ line through `irqLineAssertedForTest()`. The manual (V1.9)
  states the hold rule, that a GPIO configured as IRQ stays low until the status
  is cleared; the zero write that performs the clear is the vendor driver's own
  (`irqClearGpioAll()`, `irqClearSysAll()`), not a manual claim. Keep the two
  citations apart. The simulator's platform double does not arm the motion wake.
  Two host targets use this model: `pmic-irq` drives the header's clear sequence
  alone, and `platform-wake` compiles the real `src/FurblePlatform.cpp` and calls
  the four production call sites. The shim therefore models the GPIO
  configuration the arm path writes (`gpioSet`, `gpioSetFunc`,
  `gpioSetWakeEdge`, `gpioSetWakeEnable`), the power source, LED level, timed
  wake and RTC RAM, and holds them in a static so a second instance in a test
  observes what production did. Keep the latch, mask and GPIO-configuration
  semantics in the class comment. Do not make a mask release the line: the hold
  rule is about the status clear.

## Dependency resolution

- M5GFX, M5Unified, and TinyGPSPlus come from the repo-local PlatformIO cache
  `.pio/libdeps/m5stick-s3` (populate it with a firmware build, override with
  `FURBLE_DEP_ROOT`).
- LVGL comes from `managed_components/lvgl__lvgl`, which tracks the version
  pinned by `src/idf_component.yml` (override with `FURBLE_LVGL_DIR`).
- SDL2 comes from Homebrew or /usr/local.
- On macOS, Homebrew's `sdl2` is sdl2-compat. Its library initializer
  dlopens SDL3 and shows a blocking "Fatal error! Cannot continue! Failed
  loading SDL3 library." dialog when that load fails. Both `build.sh` and
  `CMakeLists.txt` link `libSDL3.dylib` directly with `-needed_library`, so
  dyld maps it at launch and the sdl2-compat dlopen reuses it. A real load
  failure now stops the launch with a dyld error on stderr, never a dialog.
  `otool -L sim/build/furble-sim` lists both libraries. Without SDL3 the build
  links SDL2 alone only for a real SDL2; sdl2-compat without SDL3 fails the
  build with a `brew install sdl3` message. The SDL3 `-needed_library` must
  follow SDL2 on the link line, which is why `CMakeLists.txt` passes it through
  `target_link_libraries` and not `target_link_options`: CMake emits link
  options before the libraries, and ld64 binds an undefined symbol to the
  first input dylib that exports it. SDL3 ahead of SDL2 binds `SDL_PollEvent`
  to SDL3, whose `SDL_Event` is 128 bytes against the 56 the SDL panel
  compiles against, so the poll overruns the caller's frame and
  `__stack_chk_fail` aborts with status 134 on a plain `wait 100` / `exit`
  script. `nm -m` on the binary must report `_SDL_PollEvent` from libSDL2.

### Optional native MQTT transport

The simulator's native MQTT path is opt-in with `FURBLE_SIM_MQTT=1` (or
`-DFURBLE_SIM_MQTT=ON` for CMake). It requires libmosquitto and cJSON. The
existing ESP-IDF `components/json/cJSON/cJSON.c` source is preferred when
`IDF_PATH` or `FURBLE_IDF_JSON_DIR` points to it, otherwise installed packages
are discovered by pkg-config or CMake. The default simulator does not enable
the production MQTT transport. The adapter accepts plaintext `mqtt://`
local-broker URIs
only; `mqtts://` remains fail-closed until a trust-store-backed TLS shim exists.
Under the heap model, libmosquitto and the adapter's own objects run in a
`HostAllocScope` and are never charged. `esp_mqtt_client_init()` charges what
the pinned esp-mqtt allocates on the device instead: the client and config
storage (248 and 160 bytes, from the StickS3 firmware DWARF) and the configured
in and out buffers. Destroy releases them and `start()` charges the client task
stack. Keep these figures in step with the pinned IDF when it moves.
A local broker is managed outside the simulator and its socket/PUBACK evidence
is not hardware or TLS evidence. `sim/scripts/test-mqtt-broker.sh` uses an
externally managed broker and reports active-camera resubscription after broker
restart as not exercised. Set `FURBLE_SIM_MQTT_ID` from the measured status
topic of the exact binary under test; the script does not assume a portable ID.
Fresh saved-camera fixtures use ID `1`; override with
`FURBLE_SIM_MQTT_CAMERA_ID` for an existing preference store.
The finite virtual scenario window can race external broker I/O; report such
failures as coordination-window evidence, not as a UI-service ordering defect.
The host transport charges its modelled 6 KiB esp-mqtt client task to the heap
model and returns `ESP_ERR_NO_MEM` when it cannot. A refused connection emits
both the error and the disconnect event, and a small wall-clock worker retries
the socket at the component's one-second cadence, so the production retry
accounting runs. The production owner retires that transport on the first
retryable failure and rebuilds it on the backoff deadline, so the worker's
cadence only decides how fast the first failure arrives.
`FURBLE_SIM_MQTT_FAST_RECONNECT` only shortens that cadence. The backoff gaps
themselves run on the virtual clock, so a scenario crosses them with `wait` and
reads `mqtt.retry_delay`.

## Determinism caveats

- The virtual clock makes scripted runs reproducible: two smoke runs produce
  byte-identical PNGs. That holds per binary. The Device info and About pages
  render the modelled allocator's free and minimum figures, so a binary rebuilt
  from a different revision prints different numbers on those rows and nowhere
  else in the picture.
- Fuzzer reproducibility is not total. `run-fuzz.sh` requires byte-identical
  `FUZZ EVENTS` and `FUZZ COVERAGE` lines when it replays one guarded seed, so
  the event stream and the pages it reaches are deterministic. The connect-long
  `Camera::m_Mutex` is scheduler visible, and ownership is reserved before its
  selected waiter is published. Async dialogs use a dedicated, stacked input
  group per modal: PREV/NEXT cannot escape into background controls, and an
  underlying dialog may close without detaching input from the one above it.
  Keep new modal controls on that shared ownership path rather than adding them
  directly to the page group. `Scan::m_CallbackIdle` is scheduler visible
  too. Other production mutexes are still invisible,
  so new cross-task contention needs the same measured review. Mutex priority
  inheritance is not modeled.
  `observed_delta` and `no_observed_delta` remain masked because asynchronous
  completion can move between adjacent checks without changing the reached
  state. Compare the fuzz report lines, not the log.
- Fix age is virtual too, so `gps.png` is byte-reproducible like every other
  capture. It used to be the one exception. TinyGPSPlus ages every reading
  against a global `millis()`, and its non-Arduino fallback read the host wall
  clock, so fix age depended on how long the run happened to take.
  `TinyGPS++.cpp` is now built with `__AVR__`, which suppresses only that
  fallback, and `sim/clock.cpp` supplies the virtual clock instead. Keep the two
  in step: without the build flag the simulator gets two definitions of
  `millis()`, and without the definition it gets none.
- Anything that depends on GPS fix age is therefore scriptable in virtual time,
  including the freshness window expiring and fix hold engaging. `wait` ages the
  fix exactly as it advances everything else.
- The fake scan publishes two advertisement events and a scan end from a
  background host worker. `processPendingCallbacks()` drains them on the UI
  task, so the fake never mutates `CameraList` or touches LVGL from its worker.
  The fake UART captures all writes and models receiver
  replies with `uart-mode ack|nack|timeout|malformed|partial|write-error`.
  Inject UART driver events with `uart-event data|fifo|buffer|break|parity|frame|pattern`.
  Dump writes with the `uart-dump` script verb. These controls exercise the
  production GPS binary parser, retry state machine and PCAS fallback without
  changing firmware behavior.
- The fake UART and GPS task run on a background host thread. GPS page scenarios
  therefore exercise the real cross-task ownership boundary; use the
  thread-safe GPS status snapshot rather than adding direct parser reads to a
  simulator seam.
- The full script verb set is `seed`, `wait`/`advance`, `key`/`press`,
  `btn`/`button`, `capture`, `uart-dump`, `uart-mode`, `uart-event`,
  `gps-restart`, `home`, `back`, `report`, `restart`, `action`, `print`,
  `assert`, `assert-eventually`, `assert-eventually-virtual`, `xassert`,
  `stall`, and `exit`. `home` resets to the root menu and focuses Scan. `back`
  clicks the LVGL header back button and fails on the root page. `restart`
  models a device reboot by re-executing the simulator binary once the orderly
  shutdown has joined every task, then resuming the script at the next step:
  all RAM state (threads, singletons, virtual clock, driver counters) is wiped
  like an esp_restart() while the NVS preferences file persists like flash.
  Seeds are reapplied on the resumed boot, so a persistence assertion must not
  seed the setting it toggles. The production CameraList does persist across a
  restart through the preferences file, and a reapplied `saved_camera` seed is
  idempotent because `CameraList::add_index()` overwrites by name (see
  plans/implemented/156-restart-restore-seam.md for the seam limits).
  `FURBLE_SIM_THEME` and `FURBLE_SIM_TEXTSIZE` apply only on the fresh boot;
  a UI-triggered reboot retains the NVS value selected by the restart action.
  See `docs/sim.md` for every action value and query key.
- Fuzz checkpoints contain harness state only: versioned seed/budget identity,
  PRNG state, event counters, pending event metadata, recent history, findings,
  and the FuzzMachine phase/counters. They never contain UI, Control, LVGL,
  task, or application RAM. The driver owns PID-scoped file creation, ownership
  markers, bounded reads, atomic publication, consumption, and cleanup.
  Malformed or foreign files fail closed and remain caller-owned.
  `sim/scripts/run-fuzz-restart.sh` is the focused seed-2 restart gate. It
  sets `FURBLE_FUZZ_RESTART_STEP=200`, so the restart comes from the
  fuzzer clicking the real Sensors "Restart to apply" button, found by label
  instead of a host-dependent random visit; no Linux seed from 1 to 20 reached
  one alone. Unset, the knob changes no walk. Root
  evidence records the c190 gate pass and all three 65e8 panel binaries passing
  the pinned eight-seed 600-event sweep plus the strict seed-2 restart check.
  The corrected f49 binary still needs its own retest before this behavior is
  called current validation.
- `btn` / `button` is a native input-device seam, not a focus shortcut. It
  supplies coherent pressed and released samples through the production board
  read callback and asks LVGL to read the device in its current encoder or
  button mode. This retains the firmware wake interception, long-press helper
  and shutter press/release path. A scripted hold advances virtual time past
  the long-press thresholds and supplies one additional held sample; it is a
  deterministic two-sample model, not a model of the hardware's repeat cadence.
- `sim/scripts/ui-screenshots.txt` is a capture fixture, not a navigation test.
  It must use canonical `action nav` routes, seed a saved camera before the
  connect flow, and assert `ui.page` immediately before every capture. Key
  injection is not a reliable headless menu activation path.
  Screenshot CI explicitly selects `FURBLE_SIM_NO_TOUCH=1` for the StickS3.
- Scripted runs honor a caller-provided `FURBLE_SIM_PREFS` path and never
  remove it. Runs without one receive a unique, valid zero-entry scratch store;
  only that exact generated path and its PID-specific temporary file are
  removed after a final orderly exit. When a run is about to create its own
  generated store, it reclaims generated stores whose encoded pid is dead and
  whose `.generated` ownership marker is present; live, self, caller-owned, and
  foreign-owner stores are kept. Restart ownership also
  validates the originating PID in its internal marker before adopting a
  generated path. The focused subprocess check is
  `sim/scripts/check-preferences-lifecycle.sh`; it requires an already-built
  `FURBLE_SIM_BIN`, runs in the S3 simulator CI after that build with a
  two-minute step bound, and covers the caller-owned boundary and dead-store
  reclamation.
- Scenario parsing is a pre-runtime gate: every verb has strict arity and
  numeric validation, unknown verbs/options and trailing values are rejected
  with status 2, and duplicate `seed` names are invalid. `action` lines are
  parsed once into `sim/scenario_action_t`; runtime dispatch consumes that
  typed value rather than reparsing whitespace-delimited text. UI action calls
  classify outcomes as `APPLIED`, `VALID_NO_EFFECT`, `UNAVAILABLE`, or
  `INVALID`, and malformed direct calls fail closed. Plain `action` lines
  require `APPLIED`; intentional `VALID_NO_EFFECT` or `UNAVAILABLE` outcomes
  must use `action expect no-effect ...` or `action expect unavailable ...`.
  The driver offers each action to the hardware model (`hwAction`) before the
  UI, so a hardware-model action must never reuse a UI action name. The
  hardware `companion-reject` once shadowed the pairing dialog's Reject and
  stopped the docs capture; it is now `companion-reject-central` (plan 316).
  `rtc-countdown SECONDS` is a typed action that probes the modeled BM8563
  through the same helpers `Platform::powerOffUntil()` uses, and `ir-frame` plus
  `feedback-light` are the lowest-level pin injectors for the IR/LED model. The
  board facts a panel build cannot carry are read from `Board::profileFor()`
  through the seeded profile (plan 351): sound, battery capacity, RTC backing,
  motion wake and timed wake. Never copy one of those into the simulator's own
  capability table; a second copy is what let the model claim sound on a
  speakerless StickC. The cited non-profile hardware facts (IR and LED pins and
  polarity, the shared Plus2 G19, button pins, the Plus2 part, the rail level at
  boot) live in `board_extra_t` in `sim/hardware_model.cpp` with their source in
  the comment, and `include/FurbleRtcCountdown.h` plus
  `include/FurbleIMUMotionScale.h` hold the conversions production also uses.
  `hw.psram` stays the compiled heap model while `hw.part_psram` is the fitted
  part, so the Plus2 reports no PSRAM in the image and quad on the board.
  The valid root aliases
  `page main` and `page menu` both dispatch to the root page. Signed pixel
  scrolling accepts -2147483647 through 2147483647 (plus `top`, `bottom`, and
  `next`); `INT32_MIN` is rejected because runtime negates the delta for LVGL.
- `stall <ms>` advances virtual time without running `Platform::update`. On the
  StickS3 simulator this lets scenarios expire the virtual M5PM1 watchdog while
  ordinary `wait` keeps feeding it. The `watchdog` seed is therefore accepted
  only by the StickS3 model. Specialized pre-start seeds also include
  `bulb_duration`, `gps_uart_mode`, `ble_peers`, `ble_saved`, `scan_timeout`,
  `liveness_check`, and `liveness_grace_ms`; keep their values synchronized with
  `docs/sim.md` and `validateSeed`.
- The modelled calendar chip is seeded with `rtc_model` (`off`, `unbacked` or
  `backed`), `rtc_epoch` (Unix seconds, inside 2020 to 2100) and
  `rtc_clock_lost` (keeps the register value, raises the voltage-low flag).
  Default `off` leaves `std::time()` and `TimeKeeper` on the host clock, so
  every scenario and capture run written before the model is unchanged. Pair
  `hw_profile stickc-plus2` with a modelled chip to reach the RTC-alarm timed
  wake: it is the only row whose `canTimedWake()` is the BM8563. Assert the
  model through `hw.rtc_model`, `hw.rtc_battery`, `hw.rtc_clock`,
  `hw.rtc_volt_low`, `hw.rtc_epoch` and `hw.timed_wake`, and the production
  answer through `time.valid`, `time.source`, `time.rtc_available`,
  `time.rtc_battery` and `time.epoch_s`. The sidecar is removed whenever a
  scenario seeds no model, so a fixed preferences path cannot leak a chip from
  an earlier leg.
- Memory-pressure scenarios seed `heap_internal_free` and
  `heap_internal_largest`. The pair is a post-boot measurement: WiFi, BLE, the
  companion service, the display, Control and the UI are already resident, and
  only optional services admitted afterwards are charged. `web_ui`,
  `webui_password`, `webui_gate` and `wifi_connected` configure the WebUI
  admission model. `sim/main.cpp` registers `MemoryPressure::admit()` as the
  Control admit hook, as firmware `app_main()` does, so a scenario connect is
  admitted inside `Control::addActive()`. The host build admits 4,912 bytes
  per target against 4,896 on the S3, because `sizeof(Control::Target)` is
  larger on a 64-bit host. `task_create_fail <name|all>` fails a task's `xTaskCreate`
  with the hardware-shaped `Mem alloc fail` line, which aborts the run with
  status 3 like the device. `alloc_fail <owner|any>:<bytes|any>[:<nth>]` fails
  the exact request the owner and size name on either allocator entry point,
  and `psram_free`/`psram_largest` trim a `quad` or `octal` pool to a ready but
  nearly full one; both reject a malformed value at scenario load. A block
  freed twice aborts with `SIM PANIC: heap block freed twice` instead of
  reaching the host allocator. `heap.free`, `heap.largest`,
  `heap.minimum`, `heap.counting`, `heap.counted_internal`,
  `heap.counted_external`, `heap.counted_tasks`, `heap.alloc_failures`, `heap.last_failed_task`,
  `webui.supervisor`, `webui.server`, `webui.gate`, `webui.attempts`,
  `webui.fail_closed`, `webui.gate_message`, `webui.identity` and
  `companion.gate` are the observables. The WebUI
  model runs the production gate functions and log sentence; it does not serve
  HTTPS or claim TLS parity. `memory-counted-camera-connect.txt`,
  `memory-webui-fail-closed.txt`,
  `memory-mqtt-unreachable.txt`, `memory-mqtt-low-heap-retry-limit.txt` and
  `memory-boot-combination.txt` are the scenario set. The production memory
  pressure governor runs in the simulator: `action heap-squeeze` and
  `heap-release` move the pool at runtime, `heap.pressure` reports the level,
  and `memory-pressure-webui-shed.txt` and `memory-pressure-mqtt-shed.txt` (the
  latter in `run-memory.sh`) cover pause and return.
  `hw-memory-webui-first-boot.txt` covers the return after a camera session,
  which needs the image cache drop at disconnect; it runs in the physical-button
  layout in both runners. Plan 314 PR 7 adds the
  runtime first-enable gates: `seed webui_identity_absent true` with
  `action webui-enable` runs the identity gate
  (`memory-webui-identity-gate.txt`), and `action companion-enable` runs the
  companion start gate on a companion that was off at boot
  (`memory-companion-start-gate.txt`). A seeded `companion_enabled` boot is
  already part of the seeded heap and is not charged. The allocation-abort
  fixtures `sim/fixtures/hardware/panic-*.txt` run only through
  `sim/scripts/run-panic-fixtures.sh`, which needs the default and the
  `FURBLE_SIM_MQTT=1` binaries.
- `crash-inject-panic` and `crash-inject-task-wdt` write an unclean record for
  the next `restart`; `crash.recovered`, `crash.reset`, `crash.task`,
  `crash.heap_free`, `crash.heap_largest`, `crash.uptime`, `crash.last_log`,
  `crash.pending` and the failed-allocation fields `crash.alloc_size`,
  `crash.alloc_caps`, `crash.alloc_task` and `crash.alloc_function` are
  assertable. The panic fixtures check that the allocation fields match the
  abort line. The host sidecar is removed with a generated
  preferences store. The production record writes only RTC memory and is never
  written from a panic handler: `CrashLog::update()` snapshots from a normal
  task loop and a shutdown handler marks a clean reset.
- `sim/coverage/hardware_quirks.json`, `crashes.json`, `fuzz_targets.json`,
  `permutations.json` and `memory_budget.json` are the release-gate manifests.
  `tools/check_sim_coverage.py` validates model/scenario/assertion evidence.
  `tools/check_flash_readiness.py --ready` is the only authority for a flash
  candidate. It refuses approximate hardware entries, pending fuzz results,
  unfixed failing seeds, incomplete permutations, missing memory profile dumps
  and a dirty worktree. The committed manifests hold 198 modeled hardware
  entries, 20 crash entries, 11 fuzz targets, 6,912 permutations and 13 memory
  profile scenarios. `sh sim/scripts/run-boundary-conformance.sh` runs the 27
  linked boundary ctest cases.
  The dumps are ignored generated evidence, so run
  `python3 sim/scripts/run-memory-profile.py` before the final check. Hardware
  validation is deferred; #407 has not been hardware-retested.
- `sim/memory_profile.cpp`, the tagged heap, `action memory-dump PATH` and
  `sim/scripts/run-memory-profile.py` are the memory profiler. The budget is
  compared against `sim/coverage/memory_budget.json`. `sim/scripts/run-permutations.py`
  writes the permutation result file; a `--limit` run is smoke evidence only.
- `sim/scripts/check-hardware-quirks.sh` is the fail-closed hardware gate. It
  asserts that the PSRAM-stack/flash-write, MQTT-owner-stack and MQTT-buffer
  fixtures exit non-zero with `SIM FAIL`, then runs the positive power, USB,
  WebUI, MQTT and memory scenarios.
  The simulator suppresses only the first post-stall bookkeeping feed, so the
  following assertion observes retained PMIC state before another normal UI
  cycle can feed it.
- `assert <key> <value>` fails the run on a mismatch. `xassert <key> <value>` is
  an expected-fail assert: it documents a value the app SHOULD produce once a
  pending product fix lands, prints `XFAIL (WILL_FAIL)` on a mismatch and keeps
  running, so CI stays green while the gap is on record. It is asymmetric, like
  `FURBLE_FUZZ_XFAIL_SEEDS`: when the fix lands the value matches and the run
  FAILS with `XPASS`, so the line has to be promoted back to `assert`
  deliberately instead of sitting as a silently passing xassert nobody revisits.
  `xassert board-varies <key> <value>` is the one exception, for a gap already
  closed on some panels and open on others: one scenario file runs on every
  board, so a match there prints and continues.
- The StickS3 PMIC model retains the watchdog and download-lock registers across
  `M5PM1::begin()`, just as the PMIC is independent of an ESP32 reset.
  `platform.download_lock` exposes the long-press recovery state so a scenario
  can prove that firmware never leaves manual download recovery locked.
- `sim/shim/M5PM1.h` follows M5PM1 v1.0.6: register addresses, bit fields and
  edge cases carry the vendor register in a comment. IRQ Status 1 (0x40) and
  Status 2 (0x41) are latches cleared only by a write, write 0 to clear, and
  both feed the one aggregated line into GPIO13, so `platform.pmic_irq` reads
  the pair and `platform.motion_wake` reads `blocked` while an unmasked latch
  holds it. A watchdog expiry is the vendor's system reset at zero, so it is
  modelled as a system power cycle (`platform.watchdog cycled`,
  `pmic.watchdog_cycles`, reset reason `pmic_watchdog`) rather than a status
  flag. `sim/hardware_model.cpp` owns the single PWR_CFG byte (0x06), where the
  EXT 5 V output, the status LED level and the charge enable share one
  read-modify-write hazard, and the one switched 5 V output that the GPS and IR
  holders share.
- `hw.rtc` has one verified row per profile in `sim/hardware_model.cpp`
  (`RTC_FACTS`), checked when a profile is selected and at boot. `hw.rtc_capability`
  reports `match` or `mismatch` and a mismatch also sets `hw.fail_closed`. The
  StickS3 and the Core have no RTC chip (`docs/console-commands.md`); the
  StickC family and the Core2/Tough BM8563 do. Update the row with the citation
  when a board-level pass changes a fact.
- The simulator consumes `Watchdog::PM1_TIMEOUT_S` and its watchdog boundary
  scenarios cover normal feeding, just-before expiry, exact-boundary expiry,
  and uint32 clock wrap. Keep those scenarios aligned with the host watchdog
  timing tests when changing the timeout.
- `assert-eventually <timeout-ms> <key> <value>` polls a query using a bounded
  monotonic wall-clock timeout while yielding to background simulator tasks.
  It is for cross-task state convergence after virtual time has advanced, not
  for extending a scenario's virtual-time budget. Timeout values must be from
  1 through 60000 ms. A timeout prints the last observed value and exits 1.
- `assert-eventually-virtual <timeout-ms> <key> <value>` polls once per normal
  UI tick until the query matches or the virtual deadline expires. Use it for a
  bounded device timeout that must continue to run while it is observed. It is
  nonblocking so `Platform::update`, LVGL, and scheduler handoffs keep running.
- UI-task delays advance virtual time and then perform a short host scheduler
  handoff. Preserve that handoff: it lets joinable background task threads
  observe each part of a scripted wait instead of starting work only after the
  entire virtual-time budget has elapsed. The handoff does not provide
  instruction-level preemption or core affinity; scheduler boundaries now use
  the deterministic priority gate described by plan 158.
- The mock NimBLE client pool is unlimited and a self-deleting client is not
  freed on its disconnect unless a scenario asks for both. `seed
  ble_max_clients` caps the pool at the board's
  `CONFIG_BT_NIMBLE_MAX_CONNECTIONS` (9) and `seed ble_client_selfdelete`
  models the free, and `ble.live_clients` is the guard: one client while a
  session is up, zero after a settled teardown. A scenario that walks many
  connect cycles against a peer-backed camera should carry both, because a
  client leaked per cycle is the shape of a bug that only a reboot clears and
  the simulator is otherwise blind to it. Two shapes must not carry it, and
  both are model artifacts rather than firmware behaviour: a leg that severs
  the link (`action drop`, `action ble-standby`), because the mock frees a
  link-loss client through `reapDeferredClients()` and the simulator does not
  pump it; and a FauxNY leg, because FauxNY has no radio to deliver the GAP
  disconnect its client's self-delete waits on, so the client outlives a clean
  teardown. `cancel-sweep-fuji-ui`, `cancel-sweep-fuji-pair-ui`,
  `cancel-sweep-fuji-secure-ui` and `reconnect-after-disconnect-sweep` carry
  it; every leg that does not says why in its own header (plans/implemented/172-sim-cancel-sweep.md).
- Cancel and teardown latency can be asserted in virtual time again (issue
  #279, plans/173). `Control::disconnect()` polls on the UI thread and every
  20 ms slice advances the virtual clock, so the number of slices used to be
  set by how long the host took to let the connect task run: the target task
  waiting on `Camera::m_Mutex` was invisible to the scheduler, so the turn had
  to be taken from it by a host-time deadlock breaker. `Camera::m_Mutex` is a
  `Furble::connect_mutex_t` now, which under `FURBLE_SIM` reports the wait, so
  the holder is dispatched at once and no host time reaches the clock. Assert
  provenance as well, not instead: `ble.secure_stall_aborted` says whether a
  modelled handshake ended on a link terminate or on its own deadline, which a
  bound cannot say.
  `SchedulerMutex` selects and reserves queued ownership under the scheduler
  gate before publishing a wake. Host fairness and cancellation assertions are
  coverage only until their pending validation completes.
  A `SchedulerStopped` escape from the UI task is a fail-fast boundary: it
  writes a low-level diagnostic and exits without cleanup or recovery claims.
  Exception-safe cleanup after a stopped scheduler remains future work.
- A virtual peer that answers instantly cannot model a wait. `seed
  secure_stall_ms` holds every Fujifilm peer inside
  `NimBLEClient::secureConnection()`, which is the one call in the Fujifilm
  Secure connect that takes no cancel token, and which `Camera::connect()` holds
  `Camera::m_Mutex` across. Until it existed every certified cancel landed
  either before an attempt started or after it had finished, so the entire class
  of "cancel arrives inside a live connect" was untested and the 2026-09-04
  hardware wedge (issue #271) was unreachable. The stall runs on the virtual
  clock in the simulator and on the wall clock in the host suite, through the
  hook in `lib/testing/peer/PeerStall.h`. When you find a production wait that a
  peer answers instantly, model the wait before writing the scenario.
- Camera-link faults are transport faults on the real MockNimBLE link.
  `action drop` and `action drop <n>` sever a live link with the GAP disconnect
  delivered; `action ble-kill` severs it and leaves the event queued;
  `action ble-standby` runs a flappy peer's standby drop;
  `action ble-connect-fail` and `action ble-connect-ok` toggle transport
  connect failure; `action ble-withhold-registration` and
  `action ble-allow-registration` hold a Fujifilm peer's registration
  confirmation; `action ble-secure-stall <ms>` is the runtime form of the
  `secure_stall_ms` seed, and `0` models the stale bond being refreshed.
  `seed connect_fail true` registers one
  virtual peer and fails its connects. The rig options
  are `--rig`, `--rig-port`, `--ignore-uuid-mismatch`, `--drop-notify`, and
  `--delay-ms`.
- The SDL harness models the IMU through `sim/FurbleIMUSim.cpp`, which is the host
  implementation of the same `M5.Imu` read boundary used by production code.
  Keep IMU actions and queries general enough for diagnostics, spirit-level
  orientation, and future gesture features; do not add widget-only shortcuts.
- GPS query keys include `gps.source`, `gps.satellites`, `gps.state`,
  `gps.fresh_fixes_parsed`, `gps.duty_wake_fixes_parsed`,
  `gps.duty_settled`, and `gps.config.<index>.state|attempts`.
  `gps.state` is a profiler label that a duty wake does not change, so it
  reads `standby` through a wake burst; wait on `gps.duty_settled` before
  clearing the UART journal in a standby scenario.
  `gps.fresh_fixes_parsed` is simulator-only observability of parser
  progression, so scenarios can distinguish a wake fix from a cached UART
  source. It is cumulative and includes the acquisition fix that armed a duty
  cycle, so a standby scenario treats it as a lower bound.
  `gps.duty_wake_fixes_parsed` counts only fixes accepted by a burst that
  followed STANDBY or RAIL_OFF, which isolates the wake from that baseline.
  Neither is a coherent delivered-geotag claim. Total UART write count,
  exact `$PCAS12,5*1B` command count, and the last command are available as
  `uart.count`, `uart.standby_5s_commands`, and `uart.last`. `uart.pcas03`
  reports the last `$PCAS03` sentence the driver sent, without its line ending,
  and reads empty until a scenario seeds `gps_uart_mode nack`: the sentence
  prune reaches the port only as the fallback for an unacknowledged `CFG-MSG`
  frame, and the fake receiver acknowledges every one of those by default.
  `uart.last` cannot stand in for it because the prune's own binary frames
  follow the fallback. `camera.count` reports
  the current simulated camera-list row count, allowing scan-result
  de-duplication scenarios to assert that a repeated fake advertisement does not
  add a second row.
- Duty-cycle freshness is accepted only when TinyGPS++ reports a per-byte updated,
  valid location with non-invalid quality. `e2e/gps-duty-no-fix.txt` covers a
  quality-0 burst; `e2e/gps-ephemeris-stale.txt` retains the separate bad-RMC
  checksum and ephemeris boundary.
  `scan.end_callbacks` reports scan completion callback delivery, allowing
  scenarios to catch duplicate simulated completion events.
- `e2e/gps-motion-prearm.txt` deliberately loads GPS motion before the UI arms
  the shared source, then disarms and re-arms it through real MotionSource calls;
  it asserts the gate changes without a GPS reset or setting toggle.
- `seed gps_reader_hold_ms N` holds each GPS cycle status reader for N ms of
  host time through `Sim::gpsReaderHold()`, a timing seam in
  `GPS::getCycleStatusSnapshot()` and `GPS::getReceiverStatus()`.
  `e2e/gps-reader-hold.txt` seeds 30 and asserts the cycle never degrades. It
  also opens the GPS Data page and asserts `gps.readers_lock_free`, which
  holds `m_CycleMutex` and requires all three readers to return: the page
  timer runs after the tick's UART event is handled, so timing alone cannot
  catch a lock in the page's reader. Readers used to hold `m_CycleMutex` while
  the GPS task skipped any pass it could not lock, so a reader overlapping a
  UART event lost the burst. That was the rare `gps-motion-detector` failure
  under parallel load (plans/18-gps-motion.md). Keep the seam where the
  snapshot is read: a reader lock added later then encloses the hold.
- The `scan_start_probe` boolean seed enables a concurrent callback-shaped
  probe during scan startup. `scan.start_probe_blocked` reports whether that
  callback waited for the UI mutex, guarding the watchdog-sensitive scan-start
  boundary.
- `seed ble_peers <topology>` selects the virtual radio topology (`none`,
  `fuji`, `fuji-secure`, `fuji-pair`, `fuji-ricoh-flappy`, `fuji-secure-stale`)
  and `seed ble_saved true` persists its cameras through the production
  `CameraList::match` and `save`. The `scan-distinct-rows-heartbeat.txt`
  scenario asserts both matched rows and the live watchdog after the UI task
  drains them. `fuji-secure-stale` is the 2026-09-02 X100VI bench signature: the
  central keeps a bond the camera has deleted, so every security handshake times
  out and takes the link with it, and `stale-bond-pairing-lost.txt` drives the
  recovery through to the dismissable "Pairing lost" box. `seed scan_timeout N`
  bounds the discovery scan so the production scan-end callback runs.
- `ui.connect_error` reports the connect error box as one token: `none`,
  `already_saved`, `pairing_lost`, or `connect_failed`. It reads the rendered
  title, so it proves the text reached the widget tree rather than that a flag
  was set. Dismissal is asserted in the same scenarios, on touch and under
  `FURBLE_SIM_NO_TOUCH=1`, because the OK button has to be reachable from the
  physical buttons.
- `ui.indicators_visible` counts the physical navigation objects not hidden by
  LVGL, regardless of opacity. Use `ui.legend_visible` for rendered surfaces
  when testing the Off setting. A connect modal hides the objects, and every
  teardown that returns to Main must restore a count of 3 on a `no_touch` run.
  `e2e/physical-indicators-cancel-restore.txt` covers Cancel during a slow
  FauxNY connect; `e2e/physical-indicators-failure-restore.txt` covers terminal
  failure and dismissal on all three physical-button panel profiles.
- `ui.modal_overflow` is the other half, and it exists because the first version
  of that box passed every assertion above while rendering wider and taller than
  the panel with its instruction clipped at both edges. `ui.overflow` measures
  the current menu page, and a message box lives on the top layer outside any
  page, so nothing could see it. The query walks the top layer and reports `yes`
  when a descendant leaves the display or when a label overruns the content box
  that clips it, or when a top-layer scrollable has a non-zero scroll extent.
  That last shape is the one a size-only comparison missed: the 80x160
  "Connect failed" box ended at the last row of the display with six pixels of
  its instruction below the clip box. It answers `none` when the top layer has
  no visible children, so a scenario that forgets to raise its modal cannot read
  a pass. Assert it `no` in any scenario that raises a modal.
- **A clock selector keys on the clock's presence, never on a platform macro.**
  Use `#if __has_include(<freertos/FreeRTOS.h>)`, not `#if defined(ESP_PLATFORM)`
  or any other platform test. The simulator defines no platform macro, so a
  platform test silently drops it onto `std::chrono::steady_clock` and
  `std::this_thread::sleep_for` while its scenarios advance a virtual clock: a
  wait then neither observes what the scenario did nor times out, and the
  session hangs inside one attempt. Firmware and the simulator both have the
  header and both want the tick, and the simulator's tick is the virtual clock.
  Host targets that link no FreeRTOS shim fall through to the wall clock, which
  is correct there. This cost `reconnect-registration-delay` a hang, and the
  selector that caused it looked entirely reasonable.
- `action scan-row N` activates scan result row N through its production click
  handler, `UI::beginPairing()`. Focus-driven activation of that row is not
  reproducible, so this is how a scenario reaches the already-saved refusal.
- Battery policy scenarios seed `battery_level`, `battery_voltage`,
  `battery_current`, and `battery_charging`, plus the real `auto_off` and
  `low_batt` settings. The `action battery LEVEL VOLTAGE_MV CURRENT_MA
  CHARGING` command changes the reading at runtime. `ui.low_battery` reports
  the rendered warning state and `platform.power_off` records a production
  power-off request without terminating the simulator.
  `auto_off_charging` is the explicit opt-in for auto-off while charging.
  Charging-safe and opt-in scenarios assert both production power-off and
  light-sleep surfaces; no simulator-only policy or persistence path is used.
  `sim/scripts/run-invalid.sh` requires malformed typed seed fixtures to exit
  with DSL validation status 2. Typed seeds are validated while the scenario
  file is parsed, before SDL or firmware worker threads start, so invalid input
  cannot race simulator teardown or be silently narrowed. Seed names are
  allowlisted and each seed requires exactly two arguments, preventing typos or
  trailing values from being silently ignored.
- Every bound inside the simulator except one is denominated in virtual time,
  so none of them can see a stall that stops virtual time advancing at all. The
  host wall-clock stall watchdog (`sim/watchdog.cpp`) is that one exception. It
  samples the virtual clock, the scheduler progress counter and the recorded
  phase, and on no movement for `FURBLE_SIM_WATCHDOG_SECONDS` host seconds
  (default 120, 0 disables) it prints the phase, the virtual clock, the
  scheduler task table and a native backtrace of every registered thread, then
  exits non-zero. Register a new long-lived thread with
  `Furble::Sim::watchdogRegisterThread` so it appears in that report.
- Do not tighten that bound. Boot runs before any simulator task exists and
  advances neither the virtual clock nor the scheduler counter, so across it the
  recorded phase is the only progress the watchdog can see. A 30 second bound
  was measured reporting a healthy boot on a deliberately hammered host. Each
  boot step records its own phase so a slow but progressing boot keeps resetting
  the bound; a wedged run is permanent, so a generous bound costs nothing.
  Record a new phase with `Furble::Sim::watchdogPhase` when you add a boot step.
- M5GFX starts a `dbg` thread that infers "a debugger stopped us" from a 1 ms
  `SDL_Delay` overshooting 64 ms, and latches `Panel_sdl` step-exec mode for
  512 ms. A loaded host overshoots that sleep routinely, and step-exec makes
  `Panel_sdl::display()` spin until the main thread pumps `Panel_sdl::loop()`,
  which our main thread will not do until `Platform::init()` has registered the
  panel, behind that very `display()`. That deadlocked boot for hours at full
  CPU. The `SDL_CreateThread` interposer in `sim/sdl_lifecycle.cpp` therefore
  does not start the detector; `FURBLE_SIM_SDL_STEP_DETECT=1` restores it for
  an interactive debugging session, where the stall watchdog reports the
  deadlock instead of spinning on it. Do not reintroduce a busy-wait in
  `sim/main.cpp`: spinning made the load that provokes the stall worse.
- Under `SDL_VIDEODRIVER=dummy` or `offscreen`, `sim/main.cpp` sets
  `SDL_HINT_RENDER_DRIVER=software` before `Panel_sdl::setup()`. Those drivers
  have no accelerated renderer, and without one M5GFX's `_update_scaling()`
  divides by an output size SDL never wrote, which UBSan reports as a
  float-cast or signed overflow depending on the compiler. An explicit
  `SDL_RENDER_DRIVER` still wins, and visible runs are unchanged.
  `sim/shim/FurbleSDLWrap.h` also routes `SDL_CreateRenderer` and
  `SDL_DestroyRenderer` through `sim/sdl_lifecycle.cpp`, because
  `Panel_sdl::close()` never destroys its renderer; the shim destroys any
  renderer still live before `SDL_Quit`.
- The host MQTT transport (`sim/SimMQTTClient.cpp`) allocates inside a
  `HostAllocScope`. Its adapter object, strings and reconnect thread have host
  library sizes, so counting them made `heap.free` differ between macOS and
  Linux. The device client is modelled by the task stack it charges.
- `run-e2e.sh` and `run-watchdog.sh` bound every scenario with `timeout -k 10`
  (`FURBLE_SIM_SCENARIO_TIMEOUT`, default 300 s). `run-fuzz.sh` keeps its own
  larger per-seed bound (`FURBLE_FUZZ_SEED_TIMEOUT`, default 600 s), because a
  seed is 600 events rather than one scenario. A wedged run must fail its leg,
  never hang the job. All three require GNU `timeout`, or `gtimeout` from
  coreutils on macOS, and say so if neither is installed.
- A teardown that force-completes fails the run. `sim/main.cpp` checks the
  boolean `Control::disconnect()` already returned and calls
  `requestFailureExit()`; do not discard it again.
- **A forced completion, or a drain that has not settled at teardown, is a bug
  signal and never noise. It must fail the run and the failure must name the
  state.** This rule is written down because it was learned twice. The fuzz
  teardown used to force-complete on nearly every seed by accident, so the
  signal was background noise nobody read; plan 166 fixed the starvation that
  caused it and plan 170 recorded that a settled teardown no longer reaches
  that state. What was lost with the noise was the only thing in the simulator
  that had ever been near the zombie-drain wedge of issue #271. Do not soften a
  force-completion into a warning, do not let a scenario exit with
  `control.zombies` above zero, and do not tune a drain bound upward to make a
  run green: name the state, in the failure, and fix the cause.
- The cancel sweep (`sim/scenarios/bughunt/cancel-sweep-*.txt`, plan 172) is the
  certified generalisation of that rule. For each peer topology and each connect
  entry the simulator has (the UI Connect button, the control task's own
  automatic reconnect, and the boot autoconnect), it cancels at fixed virtual
  time offsets across the connect window, repeats the pass, and after every
  single cancel asserts the same settle invariant: the drain empties inside
  `DISCONNECT_DRAIN_RECLAIM_MS`, no connect is left in flight, and Control is
  back at idle, followed by a fresh connect reaching active. Add a leg when a
  topology or a connect entry is added; do not add a scenario that cancels once
  and checks the state once.
- Every UI action that tears a session down inherits `Control::disconnect()`'s
  bounds, including the ones that look like they have nothing to do with BLE.
  `UI::doPowerOff()` calls `doDisconnect()` before `Platform::powerOff()`, so a
  power off during an uncancellable connect takes the full 30 s interactive cap
  with a frozen UI, which is the 2026-09-04 bench hang.
  `bughunt/power-off-state-matrix.txt` bounds power off from every settled
  Control state and `bughunt/power-off-during-connect-hang.txt` is the
  reproduction. When a new UI action calls into Control, bound it in a scenario
  before assuming its own work is what it costs.
- `sim/scripts/run-watchdog.sh` is the explicit M5StickS3 watchdog gate. It
  runs all retained-PMIC feed and boundary scenarios against the default freshly built
  binary; do not substitute a stale binary or a different panel profile. Its
  boundary asserts read `platform.watchdog cycled` with `pmic.watchdog_cycles`,
  because crossing the deadline is a PMIC-driven power cycle.
- Connection-state coverage: `connstate-page-sweep.txt` visits every page
  reachable during a connected session (connected menu, Remote shutter, Bulb,
  Cameras, Intervalometer, GPS Data), drops the link on each, and asserts the
  drop is surfaced there (`ui.link_alert yes`) and clears on recovery.
  `statusbar-stability.txt` asserts the status row stays stable across the
  disconnected / connected / reconnecting / GPS matrix. The CI job runs both on
  all three panel widths. Query seams (all `FURBLE_SIM` only): `ui.link_alert`,
  `ui.page_banner` (`none` off the full-screen remote pages, `yes`/`no` on them),
  `ui.bt_icon` (`hidden`/`plain`/`red` status-row reconnect icon), `ui.battery_x`
  and `ui.battery_drift` (battery icon x, and its shift from the first-read
  anchor). `action page <shutter|bulb|cameras|remote_timer|remote_gps>` reaches
  the connected sub-pages. WILL_FAIL (`xassert`) lines pending product fixes are
  the bulb-page reconnect banner (`ui.page_banner yes` on Bulb) and the exact
  battery anchor (`ui.battery_drift 0` as status icons change). The current
  audit passes that exact check on 135x240 and 320x240 but still finds drift on
  80x160, so it remains xassert until all three panels pass.
- `sim/scripts/ui-screenshots.txt` captures every modeled page for the
  screenshot CI workflow. Menu routes are position-sensitive: adding or
  removing a settings entry changes the `key down` counts in the scripts.

## Seeded UI fuzzer

- `--fuzz --seed N --fuzz-steps N [--fuzz-verbose]` (or `FURBLE_FUZZ_SEED` /
  `FURBLE_FUZZ_STEPS`) runs `sim/fuzz.cpp` instead of a script: a deterministic
  randomized stream of 27 event classes into the real UI, including taps,
  timed holds around the 1000 ms repeat threshold, scan rows, camera and
  companion pairing, BLE link loss, bulb and intervalometer runs, settings
  switches and every menu page. Crash, stale-focus, stacked-modal,
  must-fit-overflow, timer-leak and navigation-trap invariants are checked after
  each event's completed settle cycles. `sim/fuzz_machine.{h,cpp}` owns the Apply/Settle/Check/Escape/Finish
  phases and raw-output rejection sampling, while the UI task reports each
  completed `lv_task_handler` cycle through `fuzzCycleComplete`. Same seed and
  board reproduce a finding exactly. See plans/implemented/105-ui-fuzzing.md.
- A firmware restart reached by the fuzzer performs the same orderly task join
  and process re-exec as a scripted restart. Only harness RNG, counters,
  finding counts, coverage, and the last 20 event names cross the exec in a
  private unlinked descriptor. Firmware RAM and UI state are fresh, NVS
  persists, and the restart event is counted as interrupted rather than
  replayed. Checkpoint creation and restore fail closed.
- `sim/scripts/run-fuzz.sh` runs the pinned seed set and fails on any finding;
  `FURBLE_FUZZ_XFAIL_SEEDS` pins tracked-but-unfixed bugs as expected-fail. It
  currently runs the repository's guarded seed list on all three panel
  binaries. `FURBLE_FUZZ_XFAIL_SEEDS` is empty by default, so seed 3 is guarded
  again. Its old 320x240 intervalometer layout finding remains uncovered by
  the large-text sweep and is recorded independently by
  `sim/scenarios/bughunt/timer-page-large-text.txt`. Each seed also runs under
  `timeout -k`, so a scheduler deadlock fails the job instead of hanging it.
  The wrapper passes explicit `--seed` and `--fuzz-steps` values on every run;
  those CLI values take precedence over matching `FURBLE_FUZZ_SEED` and
  `FURBLE_FUZZ_STEPS` fallbacks. `--fuzz-verbose` also enables fuzzing when it
  is supplied by itself.
- `FURBLE_SIM_SANITIZE=address,undefined sh sim/build.sh` builds an instrumented
  binary for the deeper memory hunt. Off by default so the plain build stays
  fast; the `sim-sanitizers` CI job builds it on Linux and runs the e2e suite
  with LeakSanitizer on. `sim/ubsan.supp` and `sim/lsan.supp` hold only
  LVGL, M5GFX and sanitizer-runtime sites. Linux libstdc++, like the device's,
  allocates in a `std::deque` constructor where macOS libc++ does not, so a
  per-tick deque shows up as counted heap on Linux only.
- `FURBLE_SIM_SANITIZE=thread` builds the TSan binary the `sim-e2e` job runs
  the three GPS concurrency scenarios on, with `TSAN_OPTIONS` pointing at
  `sim/tsan.supp`. TSan owns the global `operator new`/`delete` there, so
  `sim/heap_count.cpp` leaves them out of that build and C++ allocations are
  not charged; no TSan scenario asserts a heap figure. The suppressions match
  function names, so a run without `llvm-symbolizer` reports the suppressed
  M5GFX `Panel_sdl` race as unsymbolized frames.
- On macOS, sdl2-compat also dlopens SDL3 by leaf name through its own rpath.
  The ASan dlopen interceptor hides that rpath, so besides the direct SDL3 link
  `sim/build.sh` adds the SDL3 directory as an rpath to sanitized Darwin
  builds. Check `otool -l` for that `LC_RPATH` before running a
  sanitized binary.
- The fuzz fit rule follows the layouts the scenarios certify. Remote shutter
  stays fit-required on physical-button builds and on the 320x240 Core touch
  model, and narrow Stick touch may scroll. Physical-button Home and Connected
  scroll by design, so they are not fit-required there; Core touch Home fits at
  every text size and Core touch Connected fits at Normal and Small. Display and
  Timer always scroll, Timer also carries extra timed-wake rows, and Bulb and
  Bulb-run are fit-required only on the touch layout. Global overlap and
  runaway-scroll checks remain unconditional; the dedicated scenarios also
  assert that labels are not clipped.

## Docs screenshots and sim capabilities

- The docs walkthrough gallery is regenerated by `sim/scripts/docs-capture.sh`,
  which builds the sim once per modeled panel (StickS3, StickC, Core, T-Deck,
  T-Watch Ultra and T-Beam Supreme) and drives the capture scenarios for each of
  the three themes (Default, Dark, Mono Furble) with every optional feature
  enabled. Output lands in `docs/img/<board>/<theme>/` for the representative
  gallery and `docs/img/<board>/pages/` for the complete default page set, plus
  the flat StickS3 default and dark sets from `docs-screenshots.txt` /
  `docs-screenshots-dark.txt`. Every modeled panel is captured in its
  physical no-touch layout; Core2 touch behavior remains a supplemental scenario
  lane, not a Core Basic screenshot. It also captures a Text size gallery on the
  StickS3 Default theme, one set per size, under `docs/img/textsize/<size>/` via
  `docs-textsize.txt`. The error and empty state set under `docs/img/states/`
  comes from `docs-states.txt` plus the certified `connect-error-notouch-dismiss`
  and `scan-already-saved` end-to-end scenarios. It finishes by recompressing
  the PNGs losslessly with `tools/optimize_png.py` and refreshing existing
  `docs/wiki/img` mirrors.
- `docs-screenshots.txt` ends with the pages that had no capture before: the IR
  page, the Cameras list, the Intervalometer and Bulb run pages, and every GPS
  and Timer submenu. They come last because the pages above them render a
  virtual-clock value, and waits inserted before those would change their
  images. The Feedback Volume page only exists while the selected output
  includes sound, so it has its own pass, `docs-screenshots-volume.txt`. Each
  name in the `ui.page` map is either captured or listed in
  `docs/ui-walkthrough.md` under "Pages that are actions, not screens".
- No gate compares a fresh render with the committed bytes. The heap rows in the
  determinism caveats above make that equality binary-dependent, so
  `ui-screenshots.yml` compares only the committed GPS satellite pair with its
  `docs/wiki/img` mirrors.
- Every script that captures a Connected frame gates the capture with
  `assert-eventually-virtual 60000 ui.connected yes`. The query is a composite readiness
  check for the Connected page, a hidden progress box, and
  `Control::STATE_ACTIVE`; the 60000 ms virtual bound is finite and keeps the
  UI task and connection work running while it waits. Remote captures also
  assert `ui.page shutter` after the real blind-entry action.
- `sim/scripts/smoke.txt` is shared by the docs boot capture, the scheduler
  fail-fast positive control, and parser/environment harnesses. It seeds the
  FauxNY and saved-camera peers, then uses `action nav scan`, `action connect`,
  and `action blind` with page/readiness assertions. Keep this flow on the
  deterministic action path: headless key injection does not drive LVGL menu
  activation. Runtime validation of the current smoke-flow revision is pending.
- `FURBLE_SIM_TEXTSIZE` picks the UI text size at launch the same way
  `FURBLE_SIM_THEME` picks the theme: the font is chosen once at UI construction
  from the TEXT_SIZE setting, so main.cpp seeds it before the UI exists. It
  accepts a name (`small` / `normal` / `large`, case insensitive) or the numeric
  setting value (`0` / `1` / `2`). Reusable for text-size capture and collision
  sweeps without navigating the roller and restarting.
- Optional-hardware presence is sim only and env gated, so the default build and
  the key-count menu routes are unchanged. A capture run sets these to make the
  gated submenus render: `FURBLE_SIM_IR` (Infrared), `FURBLE_SIM_FEEDBACK`
  (Feedback), `FURBLE_SIM_SD` (Storage). They never change on-device detection;
  the switches live in `sim/shim/FurbleSimCaps.h`.
- `FURBLE_SIM_NO_TOUCH=1` selects the non-touch physical-button layout without a
  scenario seed, so a harness can pick it per board. `FURBLE_SIM_RIG=0` builds
  without the rig so the shipped one-line header title renders. The docs
  capture uses that build, and CI does not, so its non-rig branch of
  `sim/CompanionRigTransport.cpp` must include its own `heap_count.h`.
  `FURBLE_SIM_CAPTURE_SPLASH=<png>` snapshots the boot splash before the LVGL UI
  starts.
- The touch Remote shutter page retains full-size 64 px controls. On a panel
  whose content width cannot hold three controls, native flex row wrapping
  stacks them in content-sized rows and relies on page scrolling. The
  `touch-remote-shutter-narrow.txt` scenario checks both direct page and blind
  entry routes on every modeled panel; this is supplemental Core2 touch
  behavior, not a claim that the physical-button boards have touch hardware.
  The shared `page-matrix.txt` and `overflow-sweep.txt` therefore assert page
  identity, complete labels and bounded top/bottom/top scrolling for shutter,
  rather than a universal fit. `remote-control-mode.txt` and its Small/Large
  variants keep the physical-button shutter fit-required on all three modeled
  boards; `core-touch-remote-shutter-fit.txt` and its Small/Large variants keep
  the 320x240 Core touch fit-required.
- The SDL panel attaches a mouse-driven touch device by default. A visible
  interactive run with the on-screen buttons detaches it and uses the non-touch
  layout so the floating legends remain visible; `FURBLE_SIM_NO_TOUCH=0` keeps
  touch for a deliberate mixed-input session. `FURBLE_SIM_NO_TOUCH=1` or a
  `no_touch true` seed still forces the physical-button layout in any run. None
  of the three modeled boards has a touch panel: the Sticks and Core Basic ship
  the
  non-touch layout with a 26 px navbar and 24x24 px legend buttons. On Sticks,
  Left and OK are bottom-edge indicators; default Buttons placement keeps Right
  partway down the right edge and reserves its column in page rows, while Bottom
  puts Right in the navbar.
  The reserve protects page content, but Buttons placement intentionally draws
  Right over the content area. Only the Core2, which `sim/build.sh` does not
  model, ships the touch layout, so every unseeded scenario measures a layout
  no modeled board has.
- `bughunt/stick-notouch-layout-135.txt`, `bughunt/stick-notouch-layout-80.txt`
  and `bughunt/core-notouch-layout.txt` seed `no_touch true` and are each
  certified for exactly one board, so the existing certified bug-hunt steps run
  them with no new job. One file per board on purpose: the expectations are
  geometry, and a shared file would have to soften every line to the weakest
  board. Each starts with `assert ui.nav_layout buttons`, so a lost seed fails
  loudly rather than passing against the wrong layout. Every line in them is a
  hard assert since plan 168 closed the gaps they recorded.
  `sim/scripts/run-notouch.sh` runs the whole certified bug-hunt and end-to-end
  set for one board in that layout and CI runs it on all three binaries. See
  `plans/165-sim-no-touch-layout.md` and
  `plans/168-notouch-layout-overflows.md`.
- `bughunt/display-layout-{small,normal,large}.txt` explicitly seed text size
  and physical-button layout on every panel. They require zero visible
  label/control overlaps at the top, bottom and restored top. The separate
  `display-layout-buttons-s3.txt` checks overlaps after each physical button
  sample without claiming individual setting changes. All are hard failures
  selected by the manifest; scroll extent is not a substitute for overlap.
  Each checkpoint also requires zero clipped labels. The b4 Show Title
  finding is covered by those assertions after the shared full-width setting
  label correction in plan 168. Neither metric proves full hardware parity.
- `bughunt/core-icon-grid.txt` guards its Home fit assertion with
  `assert ui.nav_layout touch`: that is the touch/Core2 fit contract, while
  `core-notouch-layout.txt` covers the physical Core Basic Home grid's
  intentional scrolling with label and endpoint checks. The Large icon-grid
  scenario prints rather than asserts Home fit and remains shared.
- `ui.nav_layout` reports `touch` or `buttons`. `ui.indicator_clearance` reports
  `clear`, `overlap` or `n/a` for the current page, and `ui.indicator_overlaps`
  gives the count. Labels, images, rollers, switches, sliders, checkboxes and
  bars are measured; containers are not. Only the drawn text extent of a label
  counts, not its flex-stretched box, and areas are clamped to the page
  viewport and LVGL's native visible-area helper clips measured leaves through
  their ancestors. Bottom placement puts all three indicators in the reserved
  band; default Buttons placement keeps Right over the content area and relies
  on the reserved row column. These queries remain regression pins: they fail
  the moment an indicator is anchored over content without that reservation.
- `ui.label_overlaps` counts the pairs of visible labels on the current page
  whose drawn text overlaps, which is the one layout defect no fit or scroll
  query can see: a grid cell holding two entries still fits and is simply
  unreadable. It shares the drawn-extent and viewport-clamp rules above. The
  walk is page-scoped, `lv_menu_get_cur_main_page` and its subtree, so a widget
  on the top layer, a message box or any other modal, is not in it and a page
  showing one still reports 0; use a capture for those.
- `ui.cut_labels` counts the visible labels on the current page that cannot draw
  all of their own text. Wrapped labels are checked in both dimensions, and a
  scrolling label is exempt only from the intrinsic-width test: it still counts
  when its drawn box escapes its immediate parent. Floating widgets are
  excluded. It is the teeth for the rule that a page honours the chosen text
  size: a page may scroll, it may never cut a name.
  Automatic menu rows keep their icon and wrap statically. Their page scrolls
  vertically when needed; `ui.row_scrolling` must stay `no` on focused rows.
  Physical no-touch scenarios assert readability and both scroll ends, while
  explicitly touch-guarded companions retain the stricter supplemental fit.
- `ui.focus_overlaps` measures conservative bounds around the focused widget's
  body, outline, and outline padding (using current LVGL width/padding/opacity)
  against unrelated visible content leaves on the current page. The focused widget's own descendants and
  ancestors are excluded, so a button's label is not self-collision. This is
  a conservative focus-decoration diagnostic; it does not certify every
  slider knob or shadow pixel.
- `ui.clipped_values` and `ui.min_name_chars` measure the spin rows, a menu
  container whose only visible children are a name label and a value label. The
  container class is part of that shape: the spirit level's readout row is a
  plain object with two labels and is not a spin row. On the narrow panels the
  name and value prefer one line, then wrap within the concrete row width so
  both remain complete. `ui.clipped_values` must read 0 because a value that
  loses a digit or its unit reads as a different setting; `ui.cut_names` must
  also read 0, while `ui.min_name_chars` reports the narrowest visible name.
  `ui.clipped_values` measures the value's box against the row's content box.
  Measuring a content-sized label against its own width is a tautology and reads
  0 however far it hangs out of the row; that mistake certified a layout that was
  losing digits.
- Scenario seams for the list pages: the `saved_camera` seed adds a saved but
  inactive camera so the Connect and Delete lists render and their buttons
  enable; `saved_cameras N` adds N saved FauxNY cameras with stable
  `Sim Camera 1..N` labels for multi-connect selection coverage;
  `ui.row_text` reports the focused row's text with whitespace as
  underscores, since a scenario expected value is a single token;
  `ui.row_checked` reports the focused multi-connect checkbox state, or `none`
  when focus is not on a checkbox; `ui.connect_count` reports the selected
  camera count; `ui.row_scrolling` reports whether that row's label is running
  LVGL's scroll animation, so a scenario proves a composed name fits rather
  than assuming it;
  the `nav` action reaches `scan`, `connect`, `delete`, `infrared`,
  `feedback` and `storage` in addition to the settings pages. `nav level_main`
  clicks the home menu Level entry (plan 153), which is a second button onto
  the shared Level page and so has no `nav level` alias of its own; it reports
  `unavailable` while the IMU gate hides the entry.
- `sim/scenarios/bughunt/page-matrix.txt` is the release gate for modeled-page
  reachability and layout. It walks the root, Connect/Scan/Delete lists, every
  settings and diagnostics route, optional Infrared/Feedback/Storage pages,
  connected-session pages, and the Bulb and intervalometer run pages. It
  asserts `ui.page` identity for every route, asserts no overflow on fit-required
  pages, and drives intentional-scroll pages to `scroll bottom` and back to
  `scroll top`, asserting both extents are zero. Narrow Stick touch shutter is
  intentionally in the latter category; the dedicated physical and Core-touch
  shutter lanes carry its strict fit assertions. Run it with
  `FURBLE_SIM_IR=1 FURBLE_SIM_FEEDBACK=1 FURBLE_SIM_SD=1` against all three
  panel builds. The CI matrix uses the same script for 80x160 M5StickC,
  135x240 M5StickS3, and 320x240 M5Stack Core, so a page that only fails on a
  particular geometry cannot hide behind a single reference panel.
- Physical 80x160 Sensors is one of those intentional-scroll pages: the measured
  fixture leaves 18 px to scroll since the Gestures entry joined it. Its shared
  scenarios, `stick-notouch-layout-80` included, assert complete labels at the
  top, bottom and restored top. `touch-sensors-default-fit` and
  `touch-sensors-small-fit` retain the stricter no-overflow contract in
  explicitly touch-guarded supplemental lanes.
- `bughunt/stickc-connected-large-imu.txt` covers the persisted-Large Connected
  page on M5StickC with IMU enabled. It asserts the gated Level entry, complete
  labels, no overlap, and indicator clearance before and after both scroll
  endpoints. Keep it certified when changing the shared legend reservation or
  text-size clamp.
- `sim/scenarios/bughunt/overflow-sweep.txt` is the complementary layout audit.
  It visits every reachable root, settings, diagnostics, capability, and
  connected-session page, asserts fit for fit-required pages, and prints the
  overflow state for intentional-scroll pages. For shutter it also checks
  labels/cuts and both scroll endpoints, matching the narrow Stick touch
  contract. CI runs it on all three panel classes with optional capabilities
  enabled. Keep route identity and scroll endpoint assertions in
  `page-matrix.txt` rather than duplicating them elsewhere.
- All simulator scenarios are catalogued in `sim/scenarios/manifest.json`.
  Every entry declares its suite owner, board matrix, capabilities, and
  expected exit status. An entry whose assertions need the optional native
  MQTT transport declares `"transport": "mqtt"`; the default is `default`, the
  ordinary build, and `--list-certified` selects one transport at a time so
  neither binary runs the other's scenarios. Obsolete scenarios must be
  non-certified with a reason.
  CI suite sweeps use the checker's `--list-certified` output rather than file
  globs, so nested and newly added certified scenarios run on every declared
  board. Keep suite runners manifest-driven: `sim/scripts/run-memory.sh` reads
  its list from the MQTT-transport selection instead of naming files.
- `seed fb_output 0..4` models the persisted feedback output selection. Page
  and overflow matrices seed `fb_output 1` so the sound volume route is truly
  reachable when feedback capability is enabled. `feedback-hidden-route.txt`
  verifies that the volume route remains unreachable when the output is Off;
  hidden controls must never be activated by simulator navigation.

## IMU injection and redraw probe

- The IMU (BMI270/MPU6886) is a physical sensor with no host counterpart, so a
  scenario injects orientation through `sim/FurbleIMUSim.cpp`, which mirrors the same
  `M5.Imu` surface (enabled, update, getAccel, getGyro) the firmware reads under
  `#if defined(FURBLE_SIM)`. Actions: `imu.accel <x> <y> <z>` (G), `imu.roll
  <deg>`, `imu.pitch <deg>`, `imu.gyro <x> <y> <z>`, `imu.enable`, `imu.disable`,
  `imu.accel.fail/recover` and `imu.gyro.fail/recover`.
  Seed `imu true` turns the IMU setting on, while `seed imu false` models the
  disabled setting and hides both optional pages. The spirit level filter,
  sensitivity curve and auto-rotate all run on the injected sample.
  `imu_accel_x/y/z` read the rendered Diagnostics > IMU live label back.
  `imu_button_visible` and `level_button_visible` report the Diagnostics and
  Connected page entries, and `level_main_button_visible` reports the home menu
  Level entry, so a scenario can prove the IMU gate hides every route rather
  than only the page contents.
  `imu_accel_updates` and `imu_gyro_updates` count actual label redraws; validity
  is tracked independently so one failed sensor does not redraw the other.
- Motion detection has three backends and the host build can only run one of
  them as a virtual event model. `seed imu_chip bmi270|mpu6886|none` picks the engine the
  modelled board carries, and `seed hw_motion 0|1|2` is the user's Auto,
  Software or Hardware choice. `motion_backend`, `motion_state`,
  `motion_wake` and `motion_interrupts` report what actually armed, read from `IMU::MotionSource`
  rather than from the diagnostics labels, so a scenario asserts the selection
  even when the IMU live page was never opened. `display` reports panel sleep
  state, which is what makes motion wake observable. The virtual hardware
  engines use fixed per-axis slope thresholds and ignore the software calibration
  scale. Drive motion with the existing `imu.accel` action and virtual time:
  there is no motion-specific action, because an engine that needs one would not
  be modelling the sensor. The simulator cannot cover the MPU6886
  `INT_STATUS` clear-on-read race with M5Unified.
  Script actions are queued onto the UI task before touching LVGL; the
  `sim_action_on_ui` query is a thread-ownership regression guard.
  `level_root_width/height` expose the pixel-sized top-level window after panel
  rotation, and `level_side_on_screen` verifies the complete moving bubble lies
  inside the active display. Keep these guards with the numeric bubble-offset
  checks: an offset can be correct while a stale portrait-width root clips the
  widget from the landscape framebuffer.
- Redraw-storm probe: the `invalidate.reset` action zeroes a counter fed by the
  LVGL `LV_EVENT_INVALIDATE_AREA` hook (`profilerInvalidationProbeCount` in
  `sim/power_profiler.cpp`), and `ui.invalidate_count` reports events since the
  reset. Hold a page at a fixed injected state over a wait and bound the count to
  catch a per-tick setter that redraws every frame (CLAUDE.md "LVGL redraw
  trap"). `redraw-steady.txt` guards the level and connected pages this way.
- Numeric bounds: alongside the exact-match `assert`, the driver has `assert_max
  <key> <n>` and `assert_min <key> <n>` (integer parse, inclusive). They express
  a redraw ceiling and a width-agnostic direction or render floor (for example
  `assert_min ui.visible_objects 1`) without pinning a per-panel pixel value.
- GPS docs use `nav gps_sats` and the `gps-satellite-page` scenario. The fake
  UART includes a fixed GSV/GSA fixture, so the capture proves the satellite
  page route and parsed counts without implying live AT6668 hardware coverage.
- A scenario that drives the fake UART and asserts receiver behaviour (the
  autobaud ladder, the acquisition deadline, the ephemeris tiers, NMEA parsing,
  the satellite pages, MON-HW, the motion detector, the GPS time-zone source,
  the failed-install path and the cycle-wait bound) lists only boards whose
  profile row names a GPS UART. `m5stack-core` left
  those matrices with plan 336 because its row is `Board::GpsPinSource::NONE`
  and `GPS::getInstance()` installs no driver there, so no seeded receiver can
  appear. The Core keeps the scenarios that only need the pages to exist
  (`page-matrix`, `overflow-sweep`, `connstate-page-sweep`), which is why the
  GPS surfaces stay gated on the setting rather than on `isEnabled()`.
- The fake UART models a receiver, not just a byte source. It records the rate
  the driver programmed and answers only when the modelled receiver rate
  matches, which is what makes the autobaud ladder and the no-receiver state
  testable. The default is a receiver that answers at any rate, so every
  scenario written before that model is unchanged. It also answers a CFG-MSG
  poll at rate 0xFFFF for MON-HW and for the three assistance messages, and it
  counts the assistance frames replayed back at it, so ephemeris replay is
  observed at the wire rather than inferred from a log line. See
  `gps_receiver`, `gps_sats`, `gps_fix_date`, `gps-receiver`, `gps-sats`,
  `gps-monhw` and `gps-eph-corrupt` in docs/sim.md.
- `seed gps_uart_install fail` fails the install instead of the receiver. The
  fake then returns `ESP_FAIL`, as the driver's allocation path does, and leaves
  the queue handle alone,
  so the production no-driver boot is exercised: no GPS task, an absent
  receiver from the shared status word, and no crash record.
  `e2e/gps-uart-install-failure.txt` is the contract scenario.
- The virtual u-blox receiver (`seed gps_model m10|m10-mia|f10`) is a UBX
  state machine with RAM, BBR and default layers, the VALSET validity rules,
  MON-VER, RXM-PMREQ standby, CFG-RST, UPD-SOS, and data sheet start times and
  currents. It owns no clock or UART: the fake feeds it bytes and asks it for
  epochs, so the host suite drives the same object. Every rule and figure cites
  plan 321; undocumented behaviour (warm start time, the flashless SOS answer,
  the byte that wakes a UART standby) is marked as an assumption in the source.
  `m10.uart_wakes` counts standby wakes caused by a received byte;
  `gps-ubx-standby` asserts it stays 0. `f10` is the dual-band variant: it
  has the four L5 signal keys, refuses a plan that splits a constellation's
  bands, and has no GLONASS key and no CFG-PM key at all, so those writes
  NAK exactly as the documents say. `f10-unnamed` is the same firmware behind
  a MON-VER module string furble does not know, which is what the capability
  probe has to settle. `gps-ubx-dual-band`, `gps-ubx-dual-band-unnamed`,
  `gps-ubx-dual-band-glonass-refused` and `gps-ubx-l1-only-refuses-l5` are
  the four contract scenarios.
  Receiver detection writes up to two MON-VER polls at GPS start, so a scenario
  that asserts `uart.count 0` must clear the journal after detection settles.
  `seed gps_m10_backup` gives the modelled board a V_BCKP supply, which
  `Platform::hasGpsBackupSupply()` reports, so BBR and the RTC survive a rail
  cut and the next start is hot. Without it a cut is cold, and a UPD-SOS
  backup (`gps_m10_flash`) restores BBR but not the RTC, so the start is warm:
  an assumption, M10 publishes no warm start time. `gps_rail_fixed` keeps the
  rail on whatever the PMIC is asked, which is the Core and Waveshare
  behaviour and what `Platform::canCutGpsRail()` then reports; the Core build
  reports false on its own. `gps_rail_refused` also keeps the rail on but
  leaves `canCutGpsRail()` true, which models a PMIC that refuses the cut (a
  Core2 on a low battery). Both seeds are applied to the hardware model, which
  is the rail's only owner; `pmic_pwr_cfg_stale` keeps the PWR_CFG byte
  snapshot taken at boot for the next panel-off read-modify-write so a lost
  update is representable. `gps_m10_unresolved` reports a 3D fix with a valid
  but unresolved time. `gps_gnss`, `gps_psm` and `gps_ana` seed the u-blox
  settings. A waking receiver prints its first epoch one measurement period
  after it starts.
- The GSV/GSA fixtures are stored as sentence bodies and checksummed at
  runtime, so a fixture cannot carry a stale hand computed checksum. The
  `default` set is the one docs/img/gps-satellites.png is pinned to; changing
  its values means regenerating that capture.
- The `modern`, `stale`, `coldstart`, `badrmc`, `emptyrmc`, `walkback` and
  `nodate` fix bursts advance their clock one second
  per burst, the way a receiver with a clock of its own does. The historic
  default burst stays frozen so every scenario and capture written against it is
  unchanged. A frozen clock is not a neutral simplification: an earlier
  ephemeris freshness rule keyed off the receiver's reported time changing, and
  the `nodate` burst passed its leg only because its clock stood still. Ticking
  it turned the leg into a replay of three frames and exposed the rule as wrong.
  If a fixture models a receiver, give it a clock that moves.
- `seed gps_uart_chunk N` serves the fix burst N bytes at a time, paced 20 ms
  apart, so a sentence spans several reads and arrives over time instead of
  being drained inside one `serviceSerial()` call. A real burst carrying GSA and
  GSV exceeds the driver's 256 byte read the same way. `gps_fix_date coldstart`
  reports a date a day behind for its first few bursts, as a unit does before it
  decodes TOW, `badrmc` sends an RMC whose checksum is broken, `emptyrmc` is the
  all-empty pre-fix RMC a receiver sends before it has a solution, and
  `walkback` walks its date forward a day per burst from far behind the cache.
  Each models a receiver state a fixture serving one perfect burst can never
  reach, and each one catches a defect that shipped in this branch.
- `emptyrmc` is worth understanding before writing anything that keys off
  TinyGPS++ update flags. The parser only dispatches a term when it is
  non-empty, so an empty date field never reaches `setDate`, yet `date.commit()`
  still runs against the previous value. The GPS replay seam therefore requires
  a complete CR/LF-terminated, checksum-valid RMC with a nonempty six-digit date
  field and consumes `isUpdated()` per encoded byte at the CR/LF completion; the
  empty sentence adds no date evidence. `gps_uart_chunk 1` plus
  `gps_uart_noise true` covers CR/LF split and bounded recovery from unterminated
  noise. `gps_uart_noise` is a strict boolean seed; malformed values fail at
  scenario load rather than silently selecting the quiet fixture. For duty
  freshness, an empty or checksum-invalid RMC likewise does not create a fresh
  location by itself; only a per-byte location update with valid coordinates and
  non-invalid quality can arm the cycle.
- The sim-e2e ThreadSanitizer leg runs `gps-concurrent-pages`,
  `gps-ephemeris-replay` and `gps-ephemeris-stale`. It is a real gate for the
  GPS task's own reads of the parser: measured five runs per cell, unlocking
  `servicePoll`'s fix read fails `gps-ephemeris-stale` 4/5 and
  `gps-ephemeris-replay` 1/5. It is **not** a gate for `storeEphemeris`, which
  measured 0/5 with its lock removed. Measure before claiming a leg does or does
  not catch something, and measure more than once: a single green run is not
  evidence of absence, and treating it as such nearly deleted this gate.
- TinyGPSPlus ages come from `millis()`. That is the same clock as
  `Platform::tick()` on the device and a different one here, so a check that
  compares a parser age against a `Platform::tick()` value passes in the
  simulator for the wrong reason. Compare reported values, not ages.

The historical 3b85 touch geometry trace measured the Sensors Restart row at zero content
width on 80x160, 135x240, and 320x240. Its percentage-sized label participated
in a parent/child shrink-wrap cycle. The production fix gives the button an
explicit page width before creating that label. Strict touch fit assertions
remain required, with `ui.cut_labels` guarding the direct symptom. At that
historical stage runtime validation remained pending; the current validation
snapshot is recorded in plan 168.

Binaries built from `daf7e870` with the corrected `f1057854` smoke script passed
six cells (three boards times non-touch and touch), each bounded at 10 seconds,
plus both-layout fail-fast
wrappers including four negative fixtures and the invalid-CLI check. Evidence
is in `~/b/pr273-f105-{smoke-80-0,smoke-80-1,smoke-s3-0,smoke-s3-1,smoke-core-0,smoke-core-1,failfast-0,failfast-1,invalid}.log`.
The smoke `scan` action is navigation only, not discovery, pairing, or radio
proof. Restart/lifecycle validation passed earlier; the integrated
master-165 composite has not been rerun. Gallery, 13 clean firmware builds,
and physical hardware remain open.
