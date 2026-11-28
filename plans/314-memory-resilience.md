# 314 - Memory resilience

Status (2026-11-13): all 14 PRs are merged on master. PR 1 #411, PR 2 #412,
PR 3 #413, PR 4a #414, PR 4b #425, PR 5 #423, PR 6 #429, PR 7 #430, PR 8 #431,
PR 9 #432, PR 10 #433, PR 11 #436, PR 12 #437, PR 13 #438, PR 14 #439. Fixes
found along the way merged as #415 to #424, #428 and #435. Two software items
remain: PR 2c font and DPI parity, and the stack-budget cycle memoization
limit recorded as row 18 of
[314-review-feedback.md](314-review-feedback.md). Sim-only: no hardware was
flashed or measured. Every number comes from datasheets, the pinned ESP-IDF source,
the sdkconfig files and the firmware's own build output.

The 2026-11-13 re-analysis below corrects the `perf tasks` stack readings
and lists the stack and config cuts that stay hardware-gated.

## Problem

The device crashed on hardware from memory exhaustion (MQTT owner stack, Home
Assistant discovery OOM, the #407 event queue) while the simulator gate passed.
The simulator did not model memory the way the hardware does:

- `CONFIG_HEAP_ABORT_WHEN_ALLOCATION_FAILS=y` is set on every board. A failed
  `malloc`, `heap_caps_malloc`, `pvPortMalloc` or `xTaskCreate` calls the
  registered failed-alloc hook and then `esp_system_abort()`
  (`components/heap/heap_caps.c`). C++ exceptions are off, so failed
  `std::string`, `std::vector` and `new` growth aborts too. Every NULL and
  `!= pdPASS` fallback in the firmware is unreachable on hardware.
- The simulator returned NULL and continued, so four certified scenarios
  asserted that the UI survived an allocation failure. Those are exactly the
  shapes that boot-looped the device.
- No `CONFIG_*` symbol reached the simulator, so `#if defined(CONFIG_SPIRAM)`
  branches such as the MQTT PSRAM queue compiled out.
- The model charges only scripted services and four named task stacks.

## Plan

Phase 1, simulator fidelity: PR 1 config parity and abort semantics, PR 2
count every allocation, PR 3 per-board baselines from datasheets and code, PR 4
stacks and gate repair. Phase 2, fixes validated in the simulator: PR 5
failed-alloc diagnostics, PR 6 the memory pressure governor that sheds optional
services in tier order, PR 7 missing gates, PR 8 per-board config tuning, PR 9
remaining audit items. Phase 3, analysis gates: PR 10 firmware clang-tidy,
PR 11 size gate, PR 12 dynamic analysis, PR 13 debug hardening, PR 14 hooks.

Abort policy: keep the abort on. Turning it off gains nothing, because the
`std::` paths abort under `-fno-exceptions` and 213 unchecked `lv_*_create`
calls would become NULL dereferences with worse diagnostics. Survival has to
come from never reaching exhaustion.

## Re-analysis 2026-11-13

State: implemented on `fix/memory-reanalysis`, stacked on #441. Sim-only: no
hardware was flashed or measured. Every figure comes from the seven release
builds of 2026-11-14, `tools/stack_budget.py`, `tools/check_size_budget.py`
and `tools/derive_sim_heap.py`.

### The `perf tasks` misreading

`perf tasks` prints `stack_high_watermark` as `usStackHighWaterMark` times
`sizeof(StackType_t)` (`src/FurbleConsole.cpp`). That is
`uxTaskGetStackHighWaterMark`, the minimum free stack in bytes. Plans 305,
308 and 311, CLAUDE.md and `include/FurbleMQTTMemory.h` read it as bytes
used. Used is the configured stack minus the reading:

| Task | Stack | Reading | Read as | Used |
| :--- | ---: | ---: | :--- | ---: |
| MQTT owner | 10,240 | 3,084 | used | about 7,156 |
| esp-mqtt worker | 4,096 | 704 | used | about 3,392 |
| NimBLE host | 16,384 | 14,200 | 87 percent used | about 2,184 |
| control | 8,192 | 7,372 | used | about 820 |
| main, MQTT connected | 12,288 | 3,020 | used, listed at 8 KiB | about 9,268 |
| companion | 4,096 | 1,884 | used | about 2,212 |

The main row explains the #398 overflow: main already used about 9 KiB at
12 KiB, so the 8 KiB cut could not hold. The pull request #398 body records
the reading at 12 KiB; plan 308 listed it at 8 KiB. The worker row held the
2,348-byte event copy that the stack walk later moved to `m_Incoming`. The
earlier 3,476-byte "MQTT-off" main figure has no source in any plan or pull
request, so the simulator now models the sourced 3,020-byte reading.

### Changes

- MQTT owner: `MQTT::taskStep` receives each queued event into `m_Received`,
  a second copy in the same never-freed block as `m_Incoming` (PSRAM when
  the queue is there). `processLifecycleEvents` checks the copied client and
  passes the event id to `handleLifecycleEvent` instead of building a
  `queued_event_t`, and
  `clearQueuedEvents` calls `xQueueReset`: the owner is the only receiver and
  every sender posts with a zero timeout, so a reset drops exactly what a
  drain would. Neither rejects a later send, so `stopClient()` now clears
  after `esp_mqtt_client_destroy()` as defence in depth. A successful stop
  already joined the client task. A stop that fails to build DISCONNECT
  leaves the task running, and destroy's own stop most likely fails too, so
  no clear order closes that upstream path. `EVENT_STORAGE_BYTES` now
  reserves the queue plus both copies without PSRAM. The StickS3 owner walk drops from 8,080 to 3,344 bytes
  (3,312 with the cut below). The 10 KiB stack and every gate are unchanged.
- Config with hardware precedent:
  - `CONFIG_ESP_WIFI_STATIC_RX_BUFFER_NUM` 10 to 6 on the six envs that had
    10. The StickS3 runs 6 since #392. ESP-IDF recommends at least the AMPDU
    RX BA window, and `CONFIG_ESP_WIFI_RX_BA_WIN` is 6 on every board.
  - `CONFIG_ESP_WIFI_IRAM_OPT` and `CONFIG_ESP_WIFI_RX_IRAM_OPT` off on
    StickS3, Waveshare and headless. The four ESP32 boards already ship
    with both off. The WiFi hot paths run from flash; throughput is not
    measured.
- Stack walk: a scoped `cuts` rule drops `lock_acquire_generic` to
  `lock_init_generic` below `__retarget_lock_acquire*`. That path is the lazy
  first-use creation of a NULL lock. `__retarget_lock_acquire*` asserts its
  lock is not NULL and passes a non-NULL copy, so it cannot run there. It is
  not a `boot_only` entry, because `__retarget_lock_init` still reaches
  `lock_init_generic` at runtime when a stream is opened. See
  `docs/stack-budget.md`.

### Refreshed per-board headroom

Derived boot heap is the `tools/derive_sim_heap.py` upper bound with WiFi,
companion and every boot task charged; the `profile-*` floors in
`sim/coverage/memory_budget.json` follow it. IRAM is the measured static
size. The tightest stack row is the smallest resolved headroom.

| Env | Derived free, before to after | Largest | IRAM, before to after | Tightest stack rows |
| --- | ---: | ---: | ---: | :--- |
| m5stick-c | 134,568 to 141,352 | 129,984 | 114,024 | `sys_evt` 688, `companion` 864 |
| m5stick-c-plus | 133,232 to 140,016 | 129,984 | 114,024 | `sys_evt` 688, `companion` 864 |
| m5stack-core | 112,320 to 119,024 | 119,024 | 115,668 | `sys_evt` 688, `companion` 864 |
| m5stack-core2 | 130,292 to 136,980 | 129,984 | 121,036 | `sys_evt` 688, `companion` 864 |
| m5stick-s3 | 174,456 to 193,312 | 193,312 | 132,864 to 114,688 | `sys_evt` 464, `companion` 624 |
| waveshare-s3-eth | 162,288 to 187,656 | 187,656 | 132,352 to 114,176 | `sys_evt` 224, `companion` 224 |
| esp32-s3-headless | not derived to 179,360 | 179,360 | 140,032 to 121,856 | `sys_evt` 224, `companion` 224 |

The ESP32 boards gain four 1,600-byte RX buffers. The S3 boards gain the 18,176 bytes of IRAM, which sit on shared
DIRAM. Waveshare and headless also gain the four RX buffers. The headless env
is now derived from its own ELF instead of the 200,000 / 160,000 default. The
three S3 IRAM budgets in `tools/size_budget.json` drop to 115,712, 114,688
and 122,880. The S3 debug budgets keep their slack until those envs are
rebuilt. Static DRAM is unchanged, because stacks and RX buffers are heap.

### After the merge of #446

#446 replaced the memoized walk with the component walk, made panic paths
count and raised `sys_evt` to 3,072, the companion to 3,840 and the WebUI
supervisor to 4,096. The merge keeps those stacks: the companion goes back to
3,840, not the 3,072 this section derived from the old walk, because the new
walk needs up to 3,600 bytes on Waveshare and headless. The stdout lock cut
was ported to the component walk as function and active-cut states and still
lowers most tasks by 112 bytes. The StickS3 MQTT owner reads 3,408 bytes,
against 8,256 under #446 alone. All seven release envs were rebuilt; every
size and stack budget passes. `tools/derive_sim_heap.py` regenerated
`sim/coverage/board_heap.json`, and the `profile-*` floors follow it.

| Env | Derived free | Largest | Tightest stack rows |
| --- | ---: | ---: | :--- |
| m5stick-c | 139,808 | 129,984 | `sys_evt` 272, `companion` 416 |
| m5stick-c-plus | 138,472 | 129,984 | `sys_evt` 272, `companion` 416 |
| m5stack-core | 117,480 | 117,480 | `sys_evt` 272, `companion` 416 |
| m5stack-core2 | 135,452 | 129,984 | `sys_evt` 272, `mqtt_client` 352 |
| m5stick-s3 | 191,768 | 191,768 | `sys_evt` 752, `gps` 832 |
| waveshare-s3-eth | 186,112 | 186,112 | `esp_timer` 192, `companion` 240 |
| esp32-s3-headless | 177,816 | 177,816 | `esp_timer` 192, `companion` 240 |

### Hardware-gated

Each needs a `perf tasks` or `perf heap` reading on hardware first. None is
changed here.

- NimBLE host stack 16 KiB to 6 to 8 KiB. About 2,184 bytes used. The reading
  did not cover Fujifilm Secure pairing, a bond write or several reconnects,
  and the walk (1,552 on the StickS3) is a lower bound behind NimBLE
  callbacks.
- MQTT owner 10 KiB to 6 KiB. The 7,156 bytes used included both event
  copies, about 4,800 bytes, so about 2,400 remain against a 3,312-byte walk.
  The 4 KiB and 6 KiB overflows were with the copies on the stack. Read the
  owner after start, a connected event and Home Assistant discovery.
- control 8 KiB to 5 KiB (about 820 used, walk 2,000 to 3,616),
  `esp_timer` 3.5 KiB to 2.5 KiB (3,068 free, about 516 used, walk 1,696 to
  2,128), SD writer 6 KiB to 4.5 KiB (walk 3,520 on Core and Core2, no
  reading).
- Waveshare and headless main 16 KiB to 8 KiB. The walk reads 3,808, but the
  StickS3 walk also read far below its real 9 KiB, so only a reading counts.
- StickC, StickC Plus, Core and Core2 main 16 KiB to 12 KiB. The walk reads
  6,992 on all four, but it is not proof of fit: `main` runs most of its
  depth through unresolved indirect calls, and the only reading, the StickS3
  in #398, used about 9,268 bytes against a 6,816-byte walk. The cut was made
  on this branch and reverted after review. It needs a `perf tasks` main
  reading on a 4 MB board and on a Core2 with MQTT connected.
- S3 LVGL allocator in PSRAM. LVGL uses the C library allocator
  (`CONFIG_LV_USE_CLIB_MALLOC`), and its objects are below
  `SPIRAM_MALLOC_ALWAYSINTERNAL` (4,096), so the object tree stays internal.
  A custom LVGL allocator could place it in PSRAM; it needs a frame-time and
  cache measurement.
- M5Unified board pin for the 4 MB boards. M5GFX is already pinned per board
  (`patches/m5gfx_board.patch`). The matching M5Unified patch would drop the
  other boards' power and pin setup. It changes power-up on the real board,
  so it needs a boot on each 4 MB board.
- S3 `CONFIG_BT_CTRL_BLE_MAX_ACT=6` against NimBLE
  `CONFIG_BT_NIMBLE_MAX_CONNECTIONS=9`. Verified in all three S3 sdkconfigs.
  The S3 controller counts every connection, scan and advertising instance
  against `MAX_ACT` (828 bytes each), six in total, so it cannot hold the
  nine connections NimBLE allows, and each scan or advertisement takes one
  more slot. The ESP32 boards set
  `BTDM_CTRL_BLE_MAX_CONN=9`. Raising `MAX_ACT` costs controller RAM;
  lowering NimBLE caps Multi-Connect. Decide with a Multi-Connect test.
- Waveshare and headless set `LOG_MAXIMUM_LEVEL` 5, assertion level 2 and
  `ESP_ERR_TO_NAME_LOOKUP`, where the StickS3 sets 3, 1 and off. Not changed:
  another branch is investigating those keys.

Validation (local, macOS, sim-only, no hardware):

- Firmware: all seven release envs build, and the four ESP32 envs were
  rebuilt after the main stack revert; `tools/stack_budget.py` passes every
  task on all seven, and `--stack mqtt=6144` on the StickS3 reads 3,312.
  `tools/check_size_budget.py` passes all seven. The S3 debug envs were not
  rebuilt.
- Host suite: 185 of 185; `tools/run_sanitized_host_tests.sh --clean`: 183
  of 183 under ASan and UBSan. `mqtt_fuzz`: seeds 1, 2, 3, 7, 42, 99 and 1000 at
  1,000 iterations plus the discovery-OOM regression. The `fuzz.mqtt` target:
  16 seeds, 7,009 iterations, 0 failures.
- `sh sim/scripts/run-e2e.sh`: 210 of 210. Alternate boards on plain
  builds: `FURBLE_SIM_BOARD_ID=m5stick-c` 65 of 65 and
  `FURBLE_SIM_BOARD_ID=m5stack-core` 69 of 69, with every main stack assert at
  16,384. `sh sim/scripts/run-memory.sh`
  (plain MQTT build): 4 of 4. `python3 sim/scripts/run-memory-profile.py`:
  13 of 13 dumps within budget.
- `python3 tools/pre_review.py --base origin/master`: 8 gates pass.
  `sh sim/scripts/check-doc-tokens.sh`: pass. clang-format 21: clean.

## PR 1: config parity and abort semantics

Implemented:

- `tools/gen_sim_sdkconfig.py` writes the memory-relevant `CONFIG_*` subset of
  one board's sdkconfig into `sdkconfig_sim.h`. `sim/build.sh` and
  `sim/CMakeLists.txt` force-include it into firmware and simulator sources
  only. M5GFX and M5Unified key on SPIRAM symbols for on-device board
  detection and keep their host paths. `CONFIG_IDF_TARGET_*` stays out for the
  same reason. The panel class picks the board; `FURBLE_SIM_SDKCONFIG`
  overrides it.
- A modelled allocation failure now calls the hook registered through
  `heap_caps_register_failed_alloc_callback`, prints
  `abort() was called: Mem alloc fail. size 0x.. caps 0x..` and `SIM PANIC`,
  writes a panic crash record and exits with status 3. The abort runs after
  the heap mutex is released, because the record queries the heap. The board
  config decides: host unit targets linked without the generated header keep
  the returning behaviour.
- The failure line carries the real caps: 0x804 internal, 0x404 PSRAM, and the
  0x1800 plan 31 recorded for the icon decode.
- `xQueueCreateWithCaps` and `vQueueDeleteWithCaps` are shimmed, so the
  production MQTT PSRAM queue branch now compiles on the StickS3 model and
  charges the PSRAM pool.
- `memory-webui-pre-gate-alloc`, `memory-mqtt-task-alloc-fail` and
  `hw-memory-psram-icon-absent` moved to `sim/fixtures/hardware/panic-*.txt`.
  `sim/scripts/run-panic-fixtures.sh` requires status 3, the hardware line and
  a panic record that the next boot reports. CI runs it in `sim-e2e`.
- `hw-memory-webui-tg1wdt` no longer claims an allocation failure before the
  recorded TG1WDT; the production gate refuses the supervisor first.
- `tests/fuzz/memory_fuzz.py` no longer forces task failures, which always
  abort. A passing random pool now proves the admission gates refused every
  service before an allocation could fail. It treats `SIM PANIC` as a crash.

Deviations from the plan:

- `xTaskCreateWithCaps` and `uxTaskGetStackHighWaterMark` are not shimmed in
  PR 1. No simulator-compiled source calls them; PR 4 adds the stack work.
- `BtDebugJournal` keys its PSRAM path on `CONFIG_IDF_TARGET_ESP32S3`, which
  stays out of the header, and on `ESP_PLATFORM`. Its simulator path is
  unchanged.
- The scripted MQTT model in `sim/hardware_model.cpp` remains until PR 2 counts
  the production path. Its allocation failures now abort like every other.
- The panic record is written by a recorder that `sim/CrashLogSim.cpp`
  registers at static initialization, so the heap model has no link
  dependency on the crash log.

Validation (local, macOS):

- `sh sim/scripts/run-e2e.sh`: 205 of 205.
- `sh sim/scripts/run-memory.sh` (MQTT build): 3 of 3.
- `sh sim/scripts/check-hardware-quirks.sh`: pass.
- `sh sim/scripts/run-panic-fixtures.sh`: 3 of 3 abort with records.
- `tests/fuzz/memory_fuzz.py` seeds 1-40, default and MQTT builds: pass.
- Host suite: 183 of 183. CMake simulator build: pass.
- Fuzz corpus after PR 1: 10 targets, 135 seed runs, 89,145 iterations, 0 failures. The psram target lost the moved icon scenario.

## PR 2: count every device allocation

Implemented and merged as #412:

- `sim/heap_count.cpp` replaces the global `operator new`/`delete` family and
  provides `furble_sim_fw_malloc`, `realloc` and `free`. LVGL's
  `lv_mem_core_clib.c`, the device allocator path for `LV_STDLIB_CLIB`, is
  compiled against them in both simulator builds.
- Counting starts one UI timer period (1 s of virtual time) after the
  production `BootTimeline::UI_FIRST_FRAME` mark, at a driver tick with no
  running LVGL animation. The seeded pairs were read from the console of an
  idle device, after the boot focus transitions released their style copies
  and after the one-second UI timers had sized their labels and layouts.
  Starting at the first frame instead charged those 2,016 settle bytes on the
  StickS3 and pushed the post-#407 budget to a false 2,391 / 1,044.
- From UI construction until counting starts, device allocations are recorded
  as baseline blocks without a charge. Freeing one after counting starts
  returns its block cost to the pool, as the device would.
- Each charge is the ESP-IDF 5.5.3 block cost: payload plus the 12-byte
  comprehensive-poisoning head and tail, rounded to 4 bytes, minimum 12, plus
  the 4-byte TLSF header.
- Default `malloc` follows `heap_caps_malloc_default`: up to
  `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL` internal first, above it PSRAM first,
  then either pool. Failure caps are 0x1000 with PSRAM malloc and 0x1800
  without, matching the plan 31 record.
- Every device task stack and TCB is charged once counting runs, not only the
  four optional services. Host tasks (`ble-radio`, `psram_probe`) are not.
- Every queue is charged at `StaticQueue_t` (84 bytes on the 32-bit port with
  queue sets) plus storage, internal through `pvPortMalloc`, or the named
  pool through `xQueueCreateWithCaps`.
- An allocation counts only on a device task thread and outside a
  `HostAllocScope`. The whole scenario driver tick is a host scope; only the
  steps that call straight into a firmware handler (actions, button presses,
  home, back and fuzz events) re-enter device counting through
  `DeviceAllocScope`. The heap model and power profiler locks, queries,
  screenshot capture, memory dumps, crash-log sidecar writes, fuzz
  bookkeeping, the WebUI model tick, the rig, scheduler bookkeeping and every
  MockNimBLE call into a virtual peer are host scopes too. Idle heap is flat
  for 70 s after the first frame.
- The StickC and Core simulator runs found the gap that made the driver a
  host scope: a `capture` step allocated a full RGB frame (230,400 bytes on the
  320x240 panel) on the UI thread and aborted against the 200 KiB pool.
- `crash-record-survives-restart` now bounds the recorded heap to 1 KiB below
  the default pool instead of asserting the untouched pool exactly, because
  each panel builds a different first page before the panic.
- `heap.counting`, `heap.counted_internal` and `heap.counted_external` are new
  observables; they include counted task stacks, and `heap.counted_tasks`
  isolates the live task charges. On a clean build a camera connect costs
  5,220 bytes internal (the 4,464-byte target task plus the connected page),
  and disconnect returns the task. Four connect cycles leave about 230 bytes per cycle in
  LVGL image cache bookkeeping, and the decompressed icons (about 4.9 KiB each)
  land in PSRAM as `heap_caps_malloc_default` routes them. That is bounded
  cache growth, not a leak. Decoded icons of 4 KiB or less stay internal on
  the S3, as on the device: evidence for the LVGL internal-working-set finding
  (audit M8).
- `memory.device_allocation_counting` joins the hardware coverage manifest
  (189 entries).

Deviations:

- The first-fit fragmentation model moves to its own PR (2b) so counting can
  be reviewed alone. `heap.largest` still uses the one-pool approximation.
- The scripted MQTT model in `sim/hardware_model.cpp` stays. The default
  build has no production MQTT, so its seeded budget scenarios still need it;
  the `FURBLE_SIM_MQTT=1` build now counts the production MQTT path as well.
- `SPIRAM_MALLOC_RESERVE_INTERNAL` is not yet modelled; PR 3 accounts for it
  in the derived baseline.
- Host objects are 64-bit. Pointer-heavy structures such as LVGL objects are
  counted at up to twice their 32-bit size, so the count is an upper bound and
  the simulator fails before the device would.
- Calls from a virtual peer back into firmware callbacks run inside the peer
  host scope and are not counted.
- The first local figures for this PR came from a build directory whose LVGL
  allocator object predated the counter defines; the cache stamp did not
  cover per-file flags. The stamp now carries the `sim/build.sh` checksum and
  every figure above is from clean builds.
- `sim/lv_conf.h` is generated from the StickS3 sdkconfig and shared by
  every panel build. Under counting, UI fuzz seed 3 aborted the Core sim on an
  8,963-byte icon decode: the shared 256 KiB image cache kept decoded icons in
  the Core's internal pool, while the Core's sdkconfig sets no cache. Each
  build now writes its own `lv_conf.h` with the board's `LV_CACHE_DEF_SIZE`;
  seed 3 then runs clean. Font and DPI parity is still open (PR 2c): StickC
  and Core sims render with 130 DPI and the 16 px default font, while the
  StickC sdkconfig sets 64 DPI and 12 px and the Core sdkconfig sets 96 DPI and
  22 px. Changing that moves their layouts and needs
  scenario re-certification.

## PR 3: per-board boot heap from datasheets and code

Implemented and merged as #413. No hardware.

- `tools/derive_sim_heap.py` reads each release env's `firmware.elf` and
  `sdkconfig.<env>`. It takes the internal 8-bit regions the pinned ESP-IDF
  registers (`components/heap/port/<chip>/memory_layout.c`) and subtracts the
  ranges it reserves: `.data`/`.bss` (`_data_start`..`_heap_start`), S3 IRAM
  code on shared DIRAM, the ESP32 ROM data, and the ESP32 BT controller
  ranges that stay reserved after NimBLE releases the classic-BT window
  (`bt.c`, `esp_bt.h`). It then subtracts the boot allocations the source
  sizes: kernel and IDF task stacks with a TCB read from the ELF's DWARF, the
  BT controller task, NimBLE pools, static WiFi RX data and management
  buffers, the GPS UART driver's allocations, the furble boot tasks (with the
  board-conditional IR and SD tasks, queues and semaphore, and the headless
  request queue) and LVGL draw buffers, each with its citation. Kernel and
  driver struct sizes come from each ELF's DWARF. Output is
  `sim/coverage/board_heap.json`.
- Each ELF's static DRAM matches PlatformIO's "RAM used" figure to the byte.
- `CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL` is not subtracted: `esp_psram.c`
  re-registers that pool with INTERNAL | DMA | 8BIT caps, so it stays in
  `heap_caps_get_free_size(INTERNAL | 8BIT)`. Plain `malloc` cannot use it.
- WiFi starts only with the WiFi setting on and an SSID stored
  (`WiFi::init`). The WiFi buffers and furble's WiFi task carry that
  condition, and the companion task and timers carry the COMPANION setting.
  The JSON reports the ceiling with each optional service off. The profile
  seeds use the all-on figure, the state of the measured seeds (WiFi, BLE,
  companion and display active) and of every MQTT and WebUI path.
- The profile runner fails a board that has neither a derived pool nor an
  entry in its explicit underived list (`stickc-plus2`, `headless-s3`).
  `esp_netif_init()` and the default event loop run on every boot, so the
  tcpip and event tasks, the loop object, its queue and its mutex are always
  charged.
- `sim/scripts/run-memory-profile.py` seeds each board profile with its
  derived free and largest upper bounds instead of the shared 200 KiB / 160
  KiB default, which an ESP32 Core can never have. The `profile-*` budget
  floors equal the derived pair, and `tests/test_sim_profile_sdkconfig.py`
  keeps them equal.
- The profile table in `sim/memory_profile.cpp` listed an 8 KiB main stack
  for `headless-s3` and `waveshare-s3-eth`; both sdkconfigs set 16 KiB. Fixed,
  and the same test now checks every row's main stack and PSRAM presence.

| Env | Static DRAM | Heap at app start | Largest span | Attributable boot | Derived free, all on | WiFi off | WiFi and companion off |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| m5stick-c | 54,928 | 255,132 | 129,984 | 120,388 | 134,744 | 157,948 | 161,484 |
| m5stick-c-plus | 54,904 | 255,156 | 129,984 | 121,748 | 133,408 | 156,612 | 160,148 |
| m5stick-s3 | 47,704 | 261,800 | 261,800 | 87,160 | 174,640 | 191,380 | 194,916 |
| m5stack-core | 54,952 | 255,108 | 129,984 | 142,612 | 112,496 | 135,700 | 139,236 |
| m5stack-core2 | 56,384 | 253,676 | 129,984 | 142,612 | 111,064 | 134,268 | 137,804 |
| waveshare-s3-eth | 52,136 | 258,136 | 258,136 | 115,228 | 142,908 | 166,124 | 169,672 |

Limit of a code-only derivation: the StickS3 console measurement already in
the repo (30,007 free, MQTT off, debug image with the 8 KiB main stack) sits
144,633 bytes below the derived bound. That gap is boot cost the source does
not size: the closed WiFi driver's task and allocations, NimBLE host state,
lwIP control blocks and the LVGL object tree, which stays internal because
its objects are below the 4 KiB PSRAM threshold. The derived figures are
therefore proven ceilings, not realistic post-boot seeds. A realistic seed per
board needs one console `heap` measurement per board, which belongs to the
deferred hardware pass. The measured StickS3 seeds remain the inputs of the
pressure scenarios.

Deviations:

- Lifecycle charges for WiFi up, BLE connect and the TLS handshake are not in
  this PR. The closed WiFi driver and mbedTLS session sizes cannot be derived
  from code alone; PR 2 already charges the open parts (task stacks, NimBLE
  peer state through the counter, LVGL).
- Findings for PR 8 from this work: the Core2 build reports 4.5 MB of RAM
  because the board has 8 MB PSRAM, yet its sdkconfig leaves `CONFIG_SPIRAM`
  off (audit H1). Regenerating the StickS3 sdkconfig drops a stale
  `CONFIG_NIMBLE_MEM_ALLOC_MODE_INTERNAL=y` alias that contradicts the file's
  `EXTERNAL` choice. Both need all six release sdkconfigs regenerated
  together.

## PR 5: failed-allocation diagnostics

State: implemented. The `esp_timer_create` return checks in
`src/FurbleMQTT.cpp` landed separately after the MQTT stack fix. The audit
found the ignored results already safe: a failed create leaves the handle
null, the hold and interval paths refuse a null timer, and the owner loop
waits for the hold and interval deadlines itself, so a failed
`esp_timer_start_once` loses only a wake. The failures are now logged and the
start result is discarded explicitly.

- The crash record is version 2 (484 bytes, was 436) and carries the failed
  allocation: size, capabilities, task and allocating function.
- `CrashLog::init()` registers `heap_caps_register_failed_alloc_callback`
  after it has consumed the previous record and written this boot's snapshot.
  ESP-IDF calls the callback on the failing task just before the abort. It
  edits the RTC record in place under the record lock: no logging, no
  allocation, and no second record on what may be a 3 KiB stack.
- The panic handler prints "Mem alloc fail" directly, never through the log
  hook, so before this change a record named the last logging task and nothing
  about the allocation.
- The console `crash` output, the summary line (`alloc_fail=... caps=... in=...
  fn=...`, now sized by `SUMMARY_BYTES`), and the simulator `crash.alloc_*`
  queries expose it. The simulator twin registers the same callback and the
  panic fixtures assert that the recorded size, caps and task match the abort
  line.
- A version 1 record from before the update fails validation once and is not
  reported. That is the documented behavior for a record format change.

## PR 6: memory pressure governor

State: implemented. `include/FurbleMemoryPressure.h` holds the policy and
`src/FurbleMemoryPressure.cpp` the one-second tick beside `CrashLog::update()`
in both UI loops. Three low readings enter a level; five clear readings leave
it, one level at a time:

| Level | Enter | Pauses | Leave |
| :--- | :--- | :--- | :--- |
| AMBER | free < 12,288 or largest < 8,192 | WebUI server | free >= 20,480, largest >= 12,288 |
| RED | free < 8,192 or largest < 6,144 | WebUI server, MQTT client | free >= 19,456 plus any internal MQTT queue storage still missing (11,996), largest >= 10,240 |

The WebUI supervisor and the MQTT owner add the level to their existing run
decision, so a pause stops the server or client exactly like a disabled
setting, without an NVS write, and the service returns through its own start
gate. The simulator's WebUI model mirrors the supervisor decision.
`action heap-squeeze` and `heap-release` move the modelled heap at runtime and
`heap.pressure` reports the level. The console `status` prints
`memory_pressure`.

Evidence: `tests/host/memory_pressure_test.cpp` (classification, debounce,
one-level recovery, the post-#394 StickS3 WebUI pair staying normal),
`memory-pressure-webui-shed.txt` (pause, no thrash while the restored server
would land below AMBER, return after release) and
`memory-pressure-mqtt-shed.txt` (pause frees the 3 KiB worker, no retries
while paused, return at AMBER).

Deviations:

- The plan's seven tiers become two. HA discovery is already gated per
  publish by `MQTTMemory::discoveryGate`. GPX logging frees no heap because
  the SD writer task and its queue stay. The BT debug journal is console-only
  and off by default. The companion keeps its task and GATT server across a
  disable (re-creating them aborted on the StickS3), and WiFi's driver pools do
  not grow at runtime, so neither would free RAM worth the outage. WiFi is
  also not production code in the simulator.
- The plan's AMBER 16 KiB threshold would pause a healthy post-#394 StickS3
  WebUI session (16,087 free), and a flat 4 KiB hysteresis would thrash. The
  thresholds keep room for a camera connect instead, and each exit level
  includes the cost of the service it re-admits.
- `ensure(bytes)` before `Control::addTarget` is not added. The RED floor
  keeps the target task's block free whenever an optional service is running;
  a demand path that sheds synchronously from the UI task can follow if a
  measured session shows a connect still failing.
- No UI status row: that is a UI change with a screenshot regeneration, and
  the console line plus the log cover diagnosis. It can follow with PR 7.
- The thresholds are derived. A hardware reading of a busy WebUI and MQTT
  session is pending with the rest of hardware validation.

## PR 7: missing gates

State: implemented. Every board aborts on a failed allocation, so each
runtime path that creates a task or a retained structure needs an admission
gate that measures internal free and largest bytes first and refuses with a
log. The audit covered five sites.

1. Runtime WebUI TLS identity task. Gated.
   `WebUIMemory::identityGate()` admits the 12 KiB `webui_tls` task only at
   20,864 free / 12,672 largest. Both runtime sites, the enable path in
   `reloadSetting()` and the replacement after a non-memory
   `httpd_ssl_start` failure, now go through `WebUI::startIdentityTask()`.
   A refusal does not create the task, clears `m_IdentityTaskActive`, writes no
   NVS and logs `TLS identity not generated: internal free N, largest N (need
   20864/12672). HTTPS stays closed; reboot or change a setting once more
   internal RAM is free to retry.` The next
   `reloadSetting()` with the WebUI on retries, as the old "reboot to retry"
   path did. The boot path in `initEarly()` stays ungated: it runs before
   WiFi, the display and the companion take their share.
2. Companion first enable. Gated. `CompanionMemory::startGate()` in the new
   `include/FurbleCompanionMemory.h` runs in `CompanionGatt::enable()` when
   `m_Task` is null, before the identity, GATT, server start, timers and task
   allocations. The floor is 7,552 free / 3,456 largest. A refusal leaves
   `m_Enabled` false, keeps the saved setting and logs `Companion not
   started: internal free N, largest N (need 7552/3456). It stays off; enable
   it again or reboot to retry.` Later enables reuse the retained task and
   services and are not gated. The task stack constant moved into the header,
   and `tools/stack_budget.json` reads it there.
3. OTA start. No gate, no code. No production path starts an OTA update.
   `OTA::PartitionSink`, `EspIdfPartitionTarget` and the MQTT OTA engine are
   compiled (`src/CMakeLists.txt`) but nothing in `src/`, `lib/` or
   `include/` outside the OTA files constructs them: no console command,
   companion characteristic (`createGatt()` says "OTA is intentionally
   reserved only"), WebUI route or MQTT handler. None of the seven release
   images links `esp_ota_begin` or a `PartitionSink` symbol (`nm
   firmware.elf`; `esp_ota_get_running_partition` is present as a
   control). When a
   transport is wired, its start allocates `esp_ota_begin`'s 52-byte
   `ota_ops_entry_t` (m5stack-core2 DWARF) plus the transport's receive
   buffer and task; that PR must add the gate with the transport.
4. `Control::Target` queue and per-camera task. No change. The
   `xQueueCreate` result in `Target::Target()` and the `xTaskCreate` `!=
   pdPASS` branch in `Control::addTarget()` are dead under abort semantics,
   and a camera connect is the core path, never refused. PR 6 did not add
   `ensure()`; instead the governor's RED floor keeps the 4 KiB target task's
   block free while any optional service runs. The NULL checks stay as
   harmless host-build fallbacks.
5. Scan start probe thread. No change. `Scan::runStartProbe()` and its
   `std::thread` are inside `#if defined(FURBLE_SIM)` and run only when a
   scenario installs a probe with `seed scan_start_probe true`. The firmware
   does not compile them.

Derived floors:

| Gate | Free floor | Largest floor | Derivation |
| :--- | ---: | ---: | :--- |
| WebUI identity | 20,864 | 12,672 | 12,288 stack + 384 task overhead + 8,192 mbedTLS heap; largest is stack + overhead |
| Companion start | 7,552 | 3,456 | 3,072 stack + 384 task overhead + 4,096 GATT database; largest is stack + overhead |

- Task overhead, 384: the largest `StaticTask_t` in
  `sim/coverage/board_heap.json` is 348 bytes (Waveshare; 336 elsewhere), and
  the stack and TCB are two blocks with a 16-byte head each (4-byte TLSF
  header, 12 bytes of comprehensive poisoning). 380, rounded up.
- mbedTLS heap, 8,192: the peak of `createIdentity()` on the pinned mbedTLS
  3.6.5 is `mbedtls_pk_write_key_pem()`'s DER buffer. `esp_config.h` always
  defines `MBEDTLS_RSA_C`, so `PRV_DER_MAX_BYTES` is the RSA bound, 47 +
  3 x 1,024 + 5 x 512 = 5,679 bytes. The key pair (128-byte
  `mbedtls_ecp_keypair` plus limbs), the subject and issuer name nodes and the
  subject string are live with it, about 6.6 KiB. Key generation and ECDSA
  signing peak near 4.6 KiB: an 8-point comb table (window 4, fixed-point
  optimization off) and the HMAC-DRBG and signing temporaries. Rounded up to
  8 KiB. The S3 boards set `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC`, so there the
  floor is conservative; the Core2 is internal.
- GATT database, 4,096: from the m5stack-core2 DWARF, 2 `NimBLEService` (68
  bytes) and 9 `NimBLECharacteristic` (92 bytes) objects, 9 initial values of
  21 bytes, the `ble_gatt_svc_def` and `ble_gatt_chr_def` arrays, the vectors,
  the NimBLE attribute and client-configuration pools that `ble_gatts_start()`
  rebuilds and the two `esp_timer`s: about 3.1 KiB with block heads, rounded
  up. The S3 boards keep the NimBLE pools in PSRAM.

Both floors hold for the measured StickS3 pairs: the post-#394 27,351 / 25,588
less the 3 KiB supervisor admits the identity task, and the pre-#394
13,543 / 12,788 admits the companion. Host checks pin both.

Simulator: the WebUI model gains `seed webui_identity_absent`,
`action webui-enable` and `webui.identity`, and runs `identityGate()` on the
runtime enable. The hardware model's runtime `action companion-enable` runs
`CompanionMemory::startGate()` and charges the retained task and GATT
database once; a seeded boot enable (`companion-boot`) is part of the seeded
heap. `memory-webui-identity-gate.txt` and `memory-companion-start-gate.txt`
squeeze the heap until the gate refuses, assert no allocation failure, release
and assert recovery.

Deviations:

- The identity floor is one constant for all boards. A per-board floor keyed on
  `CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC` would admit the S3 boards about 8 KiB
  earlier, but the header is shared with the host tests and simulator, and the
  StickS3 runtime enable already passes.
- The simulator charges only the identity stack, because the StickS3 keeps
  the mbedTLS heap in PSRAM. The gate still requires the full floor.
- The `!= pdPASS` fallbacks after each gate stay. They are dead on hardware and
  keep the host doubles meaningful.
- The companion gate tells the user to enable it again; nothing re-enables it
  automatically, because a retry loop would spend the radio on a heap that has
  not recovered.

Validation (local, macOS, sim-only, no hardware):

- Host suite: 185 of 185, including `companion-memory`, the identity checks in
  `webui-security`, the production `reloadSetting()` refusal and retry in
  `webui-handler`, and the linked `boundary-companion-gatt`.
- `sh tools/run_sanitized_host_tests.sh --clean`: 10 of 10.
- `sh sim/scripts/run-e2e.sh`: StickS3 210 of 210, StickC 65 of 65, Core 69
  of 69.
- `sh sim/scripts/run-memory.sh` (MQTT build): 4 of 4.
- `sh sim/scripts/run-panic-fixtures.sh`: pass.
- Firmware: all seven envs build; `tools/stack_budget.py` passes every task
  with zero FAIL. The supervisor and companion figures are unchanged
  (Waveshare and headless `webui` 2,992 of 3,072, `companion` 2,784 of 3,072).
- `python3 tools/pre_review.py --base origin/master`: 8 gates pass.
  `sh sim/scripts/check-doc-tokens.sh`: pass.

## PR 8: per-board config tuning

State: implemented. Every change is in the committed release sdkconfigs; all
seven release files were rebuilt together.

Changes:

- Core2: `CONFIG_SPIRAM` on, with the StickS3 PSRAM profile:
  `SPIRAM_USE_MALLOC`, `SPIRAM_MALLOC_ALWAYSINTERNAL=4096`,
  `SPIRAM_MALLOC_RESERVE_INTERNAL=32768`, `FREERTOS_TASK_CREATE_ALLOW_EXT_MEM`,
  mbedTLS and the NimBLE host in PSRAM, and the release memtest off. The Core2
  datasheet lists 8 MB quad PSRAM on GPIO16/17, which furble does not use
  there (GPS is on Port A, GPIO32/33). M5GFX and M5Unified do not key ESP32
  board detection on PSRAM. The display draw buffers already request
  `MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL`, and every PSRAM path in the firmware
  is behind `CONFIG_SPIRAM`, the same code the StickS3 runs.
- Core2: `CONFIG_ESP32_REV_MIN_3`. With PSRAM, the default revision 0 floor
  enables the rev 1 PSRAM cache workaround, which places libc in IRAM and
  overflowed `iram0_0_seg` by 1,692 bytes. Core2 and Tough ship the
  ESP32-D0WDQ6-V3 (revision 3), where the bug is fixed, so the workaround is
  not needed. The bootloader refuses an older chip instead of running it.
- Core2 debug merges `sdkconfig.spiram-memtest` like the S3 debug envs.
- Waveshare and headless: `BT_NIMBLE_MEM_ALLOC_MODE_EXTERNAL`, as on the
  StickS3. `docs/webui.md` already claimed this for the headless build.
- All boards: WiFi dynamic RX and TX buffer caps 32 to 16. Plan 305 rejected
  this because the caps are not preallocated and save nothing steady. Under
  `HEAP_ABORT_WHEN_ALLOCATION_FAILS` the cap matters: a receive burst that
  cannot allocate its buffer reboots the device, and the cap bounds that
  transient at 16 frames of about 1.6 KiB. 16 still exceeds the 6-frame
  AMPDU BA window.

Derived boot heap (`tools/derive_sim_heap.py`, upper bound): Core2 111,064 to
130,292 free and 129,984 largest, Waveshare 142,908 to 162,288. The sim models Core2
and Tough with 8 MB quad PSRAM. Their memory profile rows had stale figures (a
6 KiB MQTT owner and worker and 20 KiB internal mbedTLS) and now match the
firmware constants: 10,240 owner, 3,072 plain worker, mbedTLS external, the
32 KiB PSRAM internal reserve.

Not changed, with the reason:

- NimBLE connections 9 to 5 and bonds 15 to 8. Fewer connections caps
  Multi-Connect, a user-visible limit. Fewer bonds drops existing bonds on
  upgrade and contradicts `CompanionGatt::MAX_BONDS` (15). The saving is a few
  hundred bytes per connection.
- `SPIRAM_TRY_ALLOCATE_WIFI_LWIP`. It forces static WiFi TX buffers; plan 305
  defers it to an OTA throughput soak, which needs hardware.
- `MBEDTLS_DYNAMIC_BUFFER` on boards without PSRAM. With Core2 on PSRAM, no
  board without PSRAM runs TLS (the 4 MB boards build neither MQTT nor WebUI).
- `HEAP_POISONING_LIGHT` in release. Light and comprehensive add the same
  per-block header and canary, so it saves CPU, not memory.
- A uniform assertion level. It is a diagnostics choice, so PR 13 decides it.

Preexisting: the `board_heap.json` committed with #430 was derived from an
older ELF. Master's own build already ends static DRAM 176 bytes later on the
ESP32 boards and 184 on the StickS3 (`_heap_start` 0x3ffcb2a0 on the StickC
in both builds), so the regenerated derivation and the golden floors in
`sim/coverage/memory_budget.json` move down by that amount there. The Core2
and Waveshare floors move up to their new derived values.

Validation (local, macOS, sim-only, no hardware):

- Firmware: all seven release envs plus `m5stack-core2-debug` and
  `m5stick-s3-debug` build; `tools/stack_budget.py` passes every env. Core2
  uses 1,966,069 bytes of its 6,291,456-byte slot.
- `sh sim/scripts/run-e2e.sh`: 210 of 210. `sh sim/scripts/run-memory.sh`
  (MQTT build): pass. `python3 sim/scripts/run-memory-profile.py`: 13 of 13
  dumps within budget.
- Host suite: 185 of 185.
- `python3 tools/pre_review.py --base origin/master`: pass.
  `sh sim/scripts/check-doc-tokens.sh` and `tools/check_sim_coverage.py`: pass.

## PR 9: GPS buffer audit

The plan asked to confirm or add caps on the GPS line buffers. Every buffer
the UART bytes can grow already had a cap. This PR deletes `m_SatPartial`, a
`std::string` member no code ever read or wrote, and tightens the GSV bound:
`feedGsv` consumed every quad on a line, so a checksum-valid 96-byte line
could add more satellites than the four the format allows. It now
reads at most four, which bounds a set at 32, the `MAX_SATELLITES` publish
cap.

| Buffer | Bound | Where |
|---|---|---|
| `m_Partial` (raw NMEA line) | `SENTENCE_LEN` (96) bytes; longer lines are cut | `GPS::captureSentences` |
| `m_Sentences` ring | `SENTENCES` (8) lines of at most 96 bytes | `include/FurbleGPS.h` |
| `m_EphNmeaPartial` | 96 bytes; `$`, CR or LF resets it | `GPS::noteEphemerisDate` |
| `m_RxBuffer` | one pending frame: `MAX_BINARY_PAYLOAD` (2,048) plus the 10-byte overhead plus one UART read; NMEA bytes are drained at once | `GPS::processSerial` |
| `m_ConfigQueue` and `m_ConfigStatus` | `MAX_CONFIG_COMMANDS` (16); a full queue logs and drops | `GPS::enqueueConfig` |
| `splitNmea` fields | at most one field per byte of a 96-byte line | `lib/furble/protocol/GpsCasic.cpp` |
| GSV `TalkerSet` list | one per constellation, six values | `NmeaSatellites::setFor` |
| GSV `building` | `total <= 8` sentences of at most four satellites (enforced since this PR), repeated sentence numbers ignored: 32 | `NmeaSatellites::feedGsv` |
| GSA used list | `MAX_USED_SATELLITES` (64) | `NmeaSatellites::feedGsa` |

Not done: the optional ESP32-S3 LVGL allocator that prefers PSRAM. The plan
adopts it only if the simulator shows no redraw regression, and the simulator
does not model PSRAM access latency, so it cannot show that. It stays
deferred until a hardware timing pass.

### Fix: stack budget parsed a destructor alias from the ELF

Removing the member moved code, and `tools/stack_budget.py` then failed the
StickS3 control task: 5,216 bytes with 164 unbounded recursions, against
2,192 bytes on the parent commit. objdump labelled the shared address of
`std::_Vector_base<NimBLERemoteService*>::~_Vector_base()` by its D1 alias.
The D2 body has a `.ci` node, but the tool only skipped ELF functions whose
exact name was compiled, so it parsed the alias and read past its `retw.n`
into the literal pool. Those bytes decoded as a call to `GPS::update`, which
reaches the UI and LVGL event recursion. The tool now skips a C1/D1 alias of
a compiled body and resolves calls to it through the body's `file:symbol`
node. `body_of()` finds the C1/D1 by walking the `_ZN...E` nested name: its
length-prefixed source names, substitutions and template arguments. So
`A::ABC1()` is left alone and the destructor of a class `Foo2` still resolves.
The alias is skipped only when `objdump -t` puts it at its body's address; a
distinct C1 or D1, as with virtual bases, is parsed.
The control task is back at 2,192 bytes, and the StickS3 main task lists 23
fewer callees without a frame. `tests/test_stack_budget.py` covers the alias.
All nine envs built for PR 8 still pass with the fixed tool.

Validation: m5stick-s3 and esp32-s3-headless build and pass the stack budget;
the default and MQTT simulator builds; e2e 210 of 210; `run-memory.sh`; the
memory profile 13 of 13; host 185 of 185; `pre_review.py`, the doc token check
and `check_sim_coverage.py`.

## PR 10: static analysis on the firmware and raw ownership

The gate ran clang-tidy only with the host and simulator compile databases,
skipped any changed source missing from both, and had no ownership check.

- `tools/firmware_compile_db.py` rewrites the `pio run -t compiledb` database
  for clang. Released LLVM has no Xtensa target, so it uses an i686 stand-in:
  32-bit, little-endian, and its `a` constraint accepts the `=a` outputs of
  the Xtensa FreeRTOS port. riscv32 was tried first and rejects them. It
  defines `__XTENSA__`, drops GCC-only flags, adds the toolchain's libstdc++
  and newlib as system headers, and passes `-w`, because GCC owns compiler
  warnings on firmware. Every furble source parses with zero errors. The
  m5stick-s3 database covers 75 sources and the m5stick-c database 73.
- With both firmware databases, every tracked production source is in a
  database except `sim/env_mutation_guard.c`, a Linux `LD_PRELOAD` helper. It is
  named in `NO_COMPILE_DB`; any other source without a compile command now
  fails the gate instead of being skipped.
- `cppcoreguidelines-owning-memory` is on, with its legacy-resource lists
  empty: `FILE` handles and the C allocators are left to the path-sensitive
  `clang-analyzer-unix.Stream` and `unix.Malloc` checks, which need no
  annotations on C APIs. `bugprone-unchecked-optional-access` was already on
  through `bugprone-*` and has no findings. The memory families are
  `WarningsAsErrors`. A promoted check inside a vendored header, such as the
  M5GFX `LGFXBase.hpp` deletes, is not reported as a compile failure; any other
  clang-tidy error still is.
- `bugprone-invalid-enum-default-initialization` is off: ESP-IDF config
  structs are zero-initialized by contract and several of their C enums have
  no zero enumerator.
- The UI and headless request queues used raw `new` and `delete`. They now
  build a `std::unique_ptr`, `release()` it into the queue and `reset()` it on a
  failed send, and every drain wraps the received pointer. The remaining
  `new` sites are placement new into static or preallocated storage and the
  simulator's FreeRTOS and IDF handle shims; each carries a NOLINT with that
  reason.

Running the gate over all 104 sources with the four databases found these
preexisting issues, fixed here:

| Site | Finding | Fix |
|---|---|---|
| `lib/furble/Scan.cpp` | use-after-move of the probe worker (path-insensitive; the move and join were guarded by the same flag) | the blocked branch moves and returns, so `join()` is unconditional after it |
| `include/FurbleMemoryPressure.h` | `clears()` indexed `ENTER` with an unchecked level | a level past RED returns false |
| `src/FurbleSD.cpp` | `getPin()` returns `int8_t`, so `cs == 255` could never match | dropped; the gpio cast goes through `uint8_t` after the `>= 0` check |
| `src/FurbleWiFi.cpp` | `g_ScanShowHidden` written, never read | deleted |
| `src/main.cpp` | unused headless `count`; implicit `T**` to `void*` at the queue calls | deleted; explicit casts |
| `src/FurbleCalibrate.cpp` | corner initializers missed the union braces | `{{x, y}}` |
| `src/FurbleUIIntervalometer.cpp` | unit switch had no default | `default: break` |
| `lib/furble/NikonBase.cpp` | C-style casts (cppcheck) | `reinterpret_cast` |
| `lib/furble/DJIOsmo.cpp`, `Lumix.cpp`, `sim/heap_model.cpp` | values only logged, or used on PSRAM boards only | `[[maybe_unused]]`, a narrower scope, or a NOLINT naming the board condition |
| `sim/PreferencesSim.cpp` | `std::move` of a `const` copy | non-const |
| `src/FurbleIR.cpp`, `src/FurbleEthernet.cpp` | GPIO 46 cast out of range on the ESP32 database; destructor may throw | NOLINT: only the S3 image runs on a StickS3; firmware has no exceptions |

`static-analysis.yml` installs PlatformIO, generates both firmware databases
and passes them to the gate, then runs the tool tests. Fork Actions are
disabled, so this was validated locally only.

## PR 4c: exact stack walk and panic paths

State: implemented. StickS3 and Waveshare measured locally. The other five
release envs and the debug envs are measured by the firmware CI dispatch on
the PR. The PR does not merge until every env passes there.

Motivation. The PR 4a walk memoized each function once. A function first
reached inside an open cycle had that cycle's back edge cut, and the value was
reused on every other path, so depth behind the cut was lost. A follow-up was
owed to replace the walk and to decide how panic paths count.

Algorithm. `tools/stack_budget.py` collapses the reachable call graph into
strongly connected components (iterative Tarjan) and takes the longest path
over the DAG. A one-pass component (no recursion bound above 1) is walked
exactly: every simple path through it is enumerated, up to 200,000 paths per
component, and the path leaves through its last member's deepest callee. Past
the budget a bounded component is charged the sum of its frames, which bounds
any simple path. A component with more passes pays `passes` times its frame
sum. Only `main`'s 410-member LVGL component, a known limit, exceeds the
budget; it keeps the greedy walk and stays a lower bound. The walk takes
0.4 s of the run on the StickS3; loading the `.ci` files and the objdump pass
dominate. On a synthetic graph the old walk reports 440 bytes of frames where
the real path is 756, which `tests/test_stack_budget.py` keeps. A randomized
check against brute force agreed on 3,000 graphs.

Panic decision. Panic paths count, and the handler's own depth counts too.
`abort()`, `__assert_func` and `esp_system_abort()` end in
`esp_system/panic.c` `panic_abort`, which executes `ill`. The exception enters
`xtensa/xtensa_vectors.S` `_xt_user_exc`, which stays on the faulting task's
stack ("we'll stay on the user stack for exception handling"), pushes the
`XT_STK_FRMSZ` frame and calls the `_xt_exception_table` entry that
`xtensa/xtensa_intr.c` sets to `xt_unhandled_exception`. That runs
`panic_handler` and `esp_panic_handler` on the same stack. Release builds
print and reboot with no core dump. The PSRAM boards' debug core dump gets
its own stack through `CONFIG_ESP_COREDUMP_USE_STACK_SIZE`. An overflow in the
handler loses the panic output, so the manifest's `panic` entry makes
`panic_abort` call one node carrying the handler's depth, walked once with a
nested panic not followed (`PANIC_ENTRY_COUNT_MAX` restarts the chip). The
exception frame is already in the port overhead.

`infeasible_calls` removes a call edge only with a file:line citation of the
guard that makes it unreachable. Five edges: `esp_cache_get_alignment` to
`esp_log` (null output pointer; every caller passes an address), the
copy-on-write string's `_S_create` length throw and `_S_construct` null throw
(the two depth 1 claims the old walk honoured by accident of order),
`cache_hal_get_cache_line_size` to `abort` (`HAL_ASSERT` on a level every
caller passes valid) and `rtc_clk_xtal_freq_get` to `esp_log` (the bootloader
stores the crystal frequency). Without them the handler alone measured 1,328
bytes on the StickS3 and 1,552 on Waveshare, and about 10 KB of stacks would
have grown for paths the source rules out.

Before and after, bytes including port overhead:

| Task | Stack | StickS3 before | StickS3 after | Waveshare before | Waveshare after |
| :--- | ---: | ---: | ---: | ---: | ---: |
| panic handler | | | 512 | | 752 |
| main | 12,288/16,384 | 6,928 | 7,408 | 3,920 | 4,640 |
| nimble_host | 16,384 | 1,664 | 2,144 | 1,856 | 2,608 |
| sys_evt | 3,072 (was 2,304) | 1,952 | 2,432 | 2,192 | 2,944 |
| esp_timer | 3,584 | 1,920 | 2,704 | 2,128 | 3,504 |
| control | 8,192 | 2,896 | 2,816 | 3,120 | 3,648 |
| camera_target | 4,096 | 2,560 | 2,384 | 2,784 | 3,248 |
| gps | 4,096 | 2,992 | 3,392 | 3,232 | 3,984 |
| wifi | 4,096 | 2,592 | 3,072 | 3,120 | 3,872 |
| companion | 3,840 (was 3,072) | 2,560 | 2,912 | 2,960 | 3,712 |
| ir | 4,096 | 2,352 | 2,800 | | |
| mqtt | 10,240 | 8,080 | 8,256 | 8,304 | 9,056 |
| mqtt_client | 3,072 | 1,936 | 2,352 | 2,208 | 2,896 |
| webui | 4,096 (was 3,584) | 2,912 | 3,152 | 3,136 | 3,952 |
| webui_https | 8,192 | 2,640 | 2,848 | 2,864 | 3,312 |
| webui_tls | 12,288 | 7,664 | 8,144 | 7,920 | 8,672 |

Release envs in the firmware CI dispatch (run 43476535693), need in bytes;
every row passes, the ESP32 boards share one column because StickC, StickC
Plus, Core and Core2 measured the same:

| Task | Stack | ESP32 boards | StickS3 | Waveshare |
| :--- | ---: | ---: | ---: | ---: |
| panic handler | | 1,216 | 512 | 752 |
| sys_evt | 3,072 | 2,912 | 2,432 | 2,944 |
| esp_timer | 3,584 | 3,184 | 2,704 | 3,504 |
| control | 8,192 | 3,296 | 2,816 | 3,648 |
| camera_target | 4,096 | 2,864 | 2,384 | 3,248 |
| gps | 4,096 | 3,696 | 3,392 | 3,984 |
| wifi | 4,096 | 3,552 | 3,072 | 3,872 |
| companion | 3,840 | 3,424 | 2,912 | 3,712 |
| ir (StickC, Plus, S3) | 4,096 | 3,296 | 2,800 | |
| sd (Core, Core2) | 6,144 | 4,816 | | |
| mqtt (Core2) | 10,240 | 8,736 | 8,256 | 9,056 |
| mqtt_client (Core2) | 3,072 | 2,832 | 2,352 | 2,896 |
| webui (Core2) | 4,096 | 3,632 | 3,152 | 3,952 |
| webui_https (Core2) | 8,192 | 3,328 | 2,848 | 3,312 |
| webui_tls (Core2) | 12,288 | 7,904 | 8,144 | 8,672 |

The ESP32 `main` row is 7,888 to 7,936 against 16,384. Every release size
budget passes. The headless env is not in that matrix; the reproducible
workflow (run 43476529248) runs its stack and size budgets on the kept build
and both pass. Headless matches Waveshare except `control` 4,096 of 8,192
and `camera_target` 3,856 of 4,096.

Debug envs. The first dispatch failed five of six debug envs against the
release stacks, because the stack protector and `-Os` make frames bigger:
the ESP32 debug builds needed `sys_evt` 3,088, `esp_timer` 3,664, `gps`
4,160, `wifi` 4,240 and `companion` 4,192 (Core2 debug also `webui` 4,128);
Waveshare debug needed `sys_evt` 3,264, `camera_target` 4,144, `gps` 4,256,
`companion` 3,968, `mqtt_client` 3,216 and `webui` 4,240. Raising the
release stacks for debug-only frames would have cost every release image
about 2 to 3 KB more, so debug images get their own sizes instead:
`sdkconfig.debug` sets `sys_evt` 3,328 and `esp_timer` 3,840, and each task
owner adds a named `..._DEBUG_EXTRA` under `FURBLE_DEBUG_BUILD`, defined only
by the `-debug` envs: `camera_target`, `gps`, `wifi`, `webui` +256 to 4,352,
`companion` +512 to 4,352 and `mqtt_client` +256 to 3,328. The manifest
records each as `debug_stack_bytes` with its cited `debug_source`, the gate
uses it for a `-debug` env and fails a debug stack below its release stack.
The companion, WebUI supervisor and MQTT client admission gates include the
margin. Host tests and the simulator build without the define and keep the
release values.

Stack changes, each raised to the measured maximum across envs rounded up to
256 bytes:

- `sys_evt`, `CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE`: 2,304 to 3,072 in all
  seven release sdkconfigs (and the deprecated alias). Waveshare needs 2,944:
  `stopNtp` unregisters an event handler, which logs, whose first call creates
  the log mutex, whose allocation leaves the heap lock through
  `vPortExitCritical`'s `configASSERT`, then the panic handler.
- Companion task, `CompanionMemory::TASK_STACK_BYTES`: 3,072 to 3,840.
  Waveshare needs 3,712: a camera snapshot loads the saved list through
  `Preferences::begin` and the NVS namespace lookup into the same log tail.
  The first-enable gate moves from 7,552/3,456 to 8,320/4,224.
- WebUI supervisor, `WebUIMemory::SUPERVISOR_STACK_BYTES`: 3,584 to 4,096.
  Waveshare needs 3,952. Its floors move from 4,608/4,096 to 5,120/4,608.

Internal RAM cost: 768 bytes on every board for `sys_evt`, 768 more while the
companion is enabled, and 512 more on Core2, StickS3, Waveshare and headless
while the WebUI runs: up to 1,536 bytes on StickC, StickC Plus and Core and
2,048 on the other four. `tools/derive_sim_heap.py`,
`sim/memory_profile.cpp`, `sim/coverage/memory_budget.json` and the host
gate tests carry the new values. `sim/coverage/board_heap.json` is
re-derived: StickS3 and Waveshare from fresh images, whose static DRAM had
already drifted from the recorded values, and the ESP32 boards from their
recorded ELF symbols with the new stack terms. The profile floors in
`memory_budget.json` follow it. The simulator memory profile run waits for
the simulator to be available again.

Deviations:

- Local builds of the other envs stalled for over an hour in the ESP-IDF
  component manager on a shared, heavily loaded machine, so their evidence is
  the CI dispatch on the PR rather than a local run.

## Follow-up: the Core OTA debug profile is a mandatory CI lane

State: implemented.

After the flash slimming `m5stack-core-debug` fits its 1,740,800-byte slot
again: 1,723,200 bytes at #438, with the stack protector left out of that
profile only. It was still a `workflow_dispatch` opt-in, so nothing stopped it
from outgrowing the slot again unnoticed. `main.yml` now builds it on every
firmware change next to `m5stack-core-usb-debug`, with the same strict stack
and size budget steps, and the `core_ota_debug` input is gone.
`tools/check_ci_workflows.py` requires both profiles in the discover env and
rejects an opt-in input or an optional Core debug entry. Tests run the real discover
step and assert its matrix holds both profiles. Release and web
installer matrices are unchanged.

## PR 14: push hooks

State: implemented.

`.githooks/pre-push` runs `tools/pre_review.py --base origin/master --head
<sha>` for every pushed ref and skips deletions. Git runs it at push time, so
it reviews the commit actually sent, including one made earlier in the same
command line. Each SHA is checked out in a temporary detached worktree, which
is removed afterwards, because `--head` steers only the diff scanners; the
workflow, scenario and coverage checks and the unit tests read the checkout. Enable it once per clone with
`git config core.hooksPath .githooks`; `git push --no-verify` skips one push.

`.claude/settings.json` is now tracked, and `.gitignore` still ignores the
rest of `.claude/`. Its `env` sets `GIT_CONFIG_COUNT=1`,
`GIT_CONFIG_KEY_0=core.hooksPath` and `GIT_CONFIG_VALUE_0=.githooks` for
every Claude Code Bash call, so an agent's push runs the same hook with no
per-clone setting. The first cut used a `PreToolUse` gate script instead.
Review showed that a gate running before the command cannot see the refs a
push sends or scope `--no-verify` to one push, so Git now does both.

Git exports `GIT_DIR` and related variables to a hook run from a linked
worktree. The first push through the hook from such a worktree ran the
scanner unit tests with them set, and the tests that build scratch
repositories committed into the real one, set `core.bare=true` and wrote a
test `[user]` into its shared config. The hook blocked that push, so nothing
reached GitHub, and the repository was restored. The hook now clears them with
`unset $(git rev-parse --local-env-vars)` before the gate runs, and a test
pushes from a linked worktree with a reviewer that fails if `GIT_DIR` reaches
it; it fails without the fix.

Setting `core.hooksPath` replaces `.git/hooks`. furble stores no Git LFS
objects, so the LFS hooks a global `git lfs install` writes there are unused.

`tests/test_push_hooks.py` pushes through real git to a local bare remote with
the settings env and a stub reviewer. It covers a clean push, a blocked push,
a push of a ref other than `HEAD`, a push with an uncommitted change,
`--no-verify` on one push only, a push from a linked worktree, and a deletion.
The stub fails unless it runs in a checkout of exactly the pushed SHA.

## PR 13: debug hardening

State: implemented.

The debug images gain four checks. None reaches a release image.

- `sdkconfig.debug` adds the FreeRTOS end-of-stack watchpoint and standalone
  heap tracing.
- `sdkconfig.stack-protector` adds `COMPILER_STACK_CHECK_MODE_NORM`. Every
  debug env merges it except the `m5stack-core-debug` OTA profile. On
  Core it costs 24,284 bytes; the image measured 1,746,997 bytes against the
  1,740,800-byte slot with it and 1,722,697 without. Heap tracing costs only
  2,376 bytes there and stays. `m5stack-core-usb-debug`, the mandatory Core
  debug build, keeps the protector.
- `FURBLE_TASK_WDT` subscribes the MQTT owner, the WebUI supervisor and the
  companion service loop to the task watchdog through
  `include/FurbleTaskWatchdog.h`, and each loop feeds it once per pass. The
  timeout logs a backtrace of every CPU. `CONFIG_ESP_TASK_WDT_PANIC` stays off
  by decision until a hardware soak shows no false trigger. Release,
  simulator and host builds compile both calls to nothing.
- The console `heap trace start [records] | stop | dump` command drives the
  tracer. `start` takes 1 to 1,000 records, default 100, and admits the
  record buffer only if the largest internal block is at least twice its
  size, so it cannot be the allocation that aborts. Other builds report that
  tracing is not enabled. The host console suite compiles the enabled path
  against an `esp_heap_trace` double and covers each of these cases.

The 8 and 16 MB partition tables end with a 256 KiB `coredump` partition right
after `ota_1`, which takes space that was unallocated. The ELF dump holds each
task's TCB and used stack; with every stack full the manifest tasks (about
106 KB on Core2), the ESP-IDF service tasks, transient tasks and headers
come to about 180 KB, and ESP-IDF writes nothing when a dump does not fit.
The first cut was 64 KiB; review showed that was too small. The debug envs for
those boards merge `sdkconfig.coredump-flash`, so a panic writes a core dump
there. `tools/check_partition_tables.py` requires that partition, its size
and its position on boards larger than 4 MB and rejects it on 4 MB tables.
Waveshare was missing from the checker and is now covered, with its release
image as the reference app size;
`tests/test_check_partition_tables.py` covers each rule.

`m5stack-core-usb-debug` used to repeat four `sdkconfig.debug` lines in its
own fragment. It now layers `sdkconfig.debug` and the protector under a
fragment that holds only its partition choice.

The debug RAM budgets were re-recorded with `check_size_budget.py --write`.
The largest budget moves are S3 DRAM +3 KiB and Core2 DRAM +4 KiB, where the
flash core dump is also on. The flash slots are unchanged and every image
fits. Every task still passes `stack_budget.py`
with the protector's frame cost.

## PR 12: dynamic analysis on every host test

State: implemented.

`tools/run_sanitized_host_tests.sh` ran three test groups by default (GPS
CASIC, GPS power cycle, preferences). It now runs every host test under ASan
and UBSan except the two ThreadSanitizer probes, which it excludes with
`ctest -E` instead of refusing the selection. `-R` still narrows a run. The
`host-sanitized.yml` job inherits the new default.

The ThreadSanitizer item needed no change: `control-connect-camera-race` and
`control-connecting-snapshot` are ctest entries that run through
`tests/host/run_tsan_race.sh`, and the `main.yml` host job runs the full
ctest suite on every firmware change.

The fuzz targets used to drop ASan and UBSan silently when the compiler
lacked them. That is now a configure error unless
`-DFURBLE_FUZZ_ALLOW_UNSANITIZED=ON`, and `tools/check_fuzz.py` reports a
finding for any fuzz binary that does not contain both the `__asan_init` and
`__ubsan_handle_` runtime symbols. It checks the binary it is about to run,
not the CMake cache, so a stale build from before this change cannot pass.
The flags used to reach only `control_fuzz` and `companion_fuzz`; `mqtt_fuzz`,
`webui_fuzz`, `settings_migration_fuzz` and `wifi_policy_fuzz` ran without
them in the normal host build. The probe now sits before the first fuzz
target, one loop applies the compile and link flags to every entry in
`FUZZ_TARGETS`, and a test requires every `*_fuzz` executable to be listed.
The normal host suite passes 185 of 185 with all six sanitized, on macOS and
on native arm64 Linux with LeakSanitizer.

The wider run found five preexisting faults, all in host doubles and tests;
no firmware source changed:

| Test | Sanitizer | Fault | Fix |
|---|---|---|---|
| `webui-fuzz` | UBSan | the host cJSON double cast an out-of-range number (7.8e145) to `int` | saturate to `INT_MAX`/`INT_MIN` like upstream cJSON; firmware uses ESP-IDF cJSON, which already does |
| `real-wifi-lifecycle` | UBSan | the WiFi stub `Control::state_t` had two values, and the test feeds all six | the stub mirrors the six production states |
| `sim-watchdog` | ASan (macOS) | the test disabled its thread's alternate signal stack on exit, discarding the one ASan installed, so ASan failed to unmap it | restore the stack the thread started with |
| `console-commands` | LeakSanitizer (Linux) | the console shim joined its task threads but never freed their three records | free them after the join |
| `boundary-sd-mount-write` | timing (emulated Linux) | the test read the GPX file once it was non-empty, before the point and closers were written | wait for a `<trkpt` and `</gpx>`; the full-card case measured the same partial file |

Results: macOS ASan+UBSan 183 of 183 (LeakSanitizer is unsupported there),
native arm64 Linux with GCC and LeakSanitizer 183 of 183, and the normal
host suite 185 of 185. Under amd64 emulation `sim-watchdog` hit its 5 s
fatal-child deadline from emulation overhead alone; native Linux passes.

## PR 11: size budget gate

State: implemented.

`tools/check_size_budget.py --env <env>` fails a build that outgrows its
flash slot or its static RAM budget. `tools/size_budget.json` records, per
env:

- `flash_slot`: the app partition size from the CSV it names. `firmware.bin`
  must fit, or the image cannot be flashed or installed over the air. A test
  checks every slot against `check_partition_tables.parse_csv`, so a
  partition change cannot leave a stale slot behind.
- `dram_bytes`: static DRAM, `.dram0.data + .noinit + .dram0.bss`. Every byte
  comes out of the boot heap that `tools/derive_sim_heap.py` derives.
- `iram_bytes`: every `.iram0.*` section.

The sections come from the ELF section headers through a small reader in the
tool, so it needs no toolchain. A RAM budget is the measured size plus at
least 512 bytes, rounded up to a KiB. Plain KiB rounding left the Core IRAM
budget 44 bytes above the image, where any unrelated change would have
failed. A change that crosses a budget raises it with `--write` and states
its reason in the PR. A test requires an entry for every `[env:*]` in
`platformio.ini`, which added the `m5stick-s3-debug-ble` bench image. A
missing build reports `FAIL <env>: not built` instead of a traceback. Firmware
CI runs the check after the stack budget on every matrix env. The matrix has
no headless build, so `reproducible.yml` runs it on the kept
`esp32-s3-headless` build through `--build-dir`, as it does the stack budget.
The slot test takes the smallest app partition, and without the ESP-IDF
package it compares the stock table against the OTA size that
`check_partition_tables.py` pins, so it never skips.

`-Wframe-larger-than=2048` from the original plan was dropped.
`tools/stack_budget.py` already checks every task's full path against its
real stack, which is stricter than a per-frame limit. On the current builds
the only frame above 2,048 bytes is `WebUI::createIdentity` (4,048), which
runs on the 12 KiB TLS identity task and passes its budget.

| Env | Flash / slot | DRAM / budget | IRAM / budget |
|---|---:|---:|---:|
| m5stick-c | 1,490,112 / 1,740,800 | 54,780 / 55,296 | 114,024 / 114,688 |
| m5stick-c-plus | 1,540,112 / 1,740,800 | 54,756 / 55,296 | 114,024 / 114,688 |
| m5stack-core | 1,614,288 / 1,740,800 | 54,884 / 56,320 | 115,668 / 116,736 |
| m5stack-core2 | 1,898,592 / 6,291,456 | 56,496 / 57,344 | 121,036 / 121,856 |
| m5stick-s3 | 1,848,896 / 3,145,728 | 47,208 / 48,128 | 132,864 / 134,144 |
| waveshare-s3-eth | 1,696,464 / 6,291,456 | 51,332 / 52,224 | 132,352 / 133,120 |
| esp32-s3-headless | 1,759,328 / 3,145,728 | 51,952 / 53,248 | 140,032 / 141,312 |
| m5stick-c-debug | 1,588,016 / 1,740,800 | 55,772 / 56,320 | 116,336 / 117,760 |
| m5stick-c-plus-debug | 1,637,488 / 1,740,800 | 55,748 / 56,320 | 116,336 / 117,760 |
| m5stack-core-usb-debug | 1,719,456 / 4,063,232 | 55,876 / 57,344 | 118,056 / 118,784 |
| m5stack-core-debug | 1,719,952 / 1,740,800 | 55,892 / 57,344 | 118,056 / 118,784 |
| m5stack-core2-debug | 2,008,368 / 6,291,456 | 57,536 / 58,368 | 123,280 / 123,904 |
| m5stick-s3-debug | 2,200,224 / 3,145,728 | 48,932 / 50,176 | 151,296 / 152,576 |
| m5stick-s3-debug-ble | 2,201,376 / 3,145,728 | 48,940 / 50,176 | 151,296 / 152,576 |
| waveshare-s3-eth-debug | 1,987,184 / 6,291,456 | 52,272 / 53,248 | 146,688 / 147,456 |

Flash is the `firmware.bin` file size, which runs about 500 bytes above
PlatformIO's "Flash used" figure because it includes the image header and
padding.

## Fix: flash slimming, every debug image back in its OTA slot

State: implemented. Size-only change: no feature, log line or console command
is removed, and IPv6 stays enabled on every board.

Master's `m5stick-c-debug` (1,760,585 bytes) and `m5stick-c-plus-debug`
(1,761,261) had outgrown the 1,740,800-byte OTA slot, and the opt-in
`m5stack-core-debug` was 1,810,109. #434 proposed a single factory slot for
the StickC debug images; this change makes it unnecessary.

| Change | Boards | Saving |
|---|---|---|
| `SD_HARDWARE` constant compiles out FATFS, SDMMC and SDSPI | StickC, StickC Plus (no SD slot) | 54 to 65 KB |
| Pairing code uses only Montserrat 16 on the 80 px panel | StickC | about 25 KB |
| `CONFIG_LOG_VERSION_2` (ESP-IDF Log V2) | all | about 31 KB of format strings plus smaller call sites; S3 release 80 KB with the two below |
| `CONFIG_LWIP_DHCPS=n`: only SoftAP used it, and SoftAP is compiled out | all | 2,916 bytes |
| `CONFIG_MBEDTLS_GCM_SUPPORT_NON_AES_CIPHER=n`: only AES-GCM is used | all | 1,804 bytes |
| `M5GFX_BOARD` pins the board in `M5GFX::autodetect` | `m5stick-c`, `m5stack-core`, `m5stick-s3`, `waveshare-s3-eth` | about 22 KB on ESP32 |

`patches/m5gfx_board.patch` adds an `#if defined(M5GFX_BOARD)` assignment at
the top of `autodetect`, so only the pinned board's arm can match and the
compiler drops every other board's probe, panel and touch driver. A pinned
board with no arm of its own, the display-less StampS3 on the Waveshare, is
returned from the ESP32-S3 section before the first probe; plan
[352](implemented/352-m5gfx-board-pin.md) records why the assignment alone did not
suppress it. PlatformIO installs `lib_deps` after `pre:` scripts run, so
`post:patches/m5gfx_board.py` applies the patch through the existing locked,
marker-checked `apply_patch`. A fresh libdeps directory was verified.
StickC Plus/Plus2 and Core2/Tough share an image and keep autodetect.
`tools/check_m5gfx_pinning.py` fails a branch where a pin stops taking
effect.

Log V2 writes one record as three vprintf calls: prefix, message, newline.
`FurbleCrashLog::logVprintf` now joins fragments up to the newline under its
lock before keeping the last line. ESP-IDF holds the stdout lock across the
three calls, so records from different tasks do not interleave. The host
double sends the V2 shape, and `crash_log_test` fails on the old hook.

Log V2 also deepens every logging path by 100 to 700 bytes. The WebUI
supervisor reached 3,136 of 3,072 bytes on Waveshare and headless, so
`SUPERVISOR_STACK_BYTES` is now 3,584 and its admission floors 4,608 / 4,096.
The WebUI e2e scenarios and the two memory budget floors move by exactly
those 512 bytes; the pressure and gate decisions they test are unchanged.

Rejected: IPv6 off (required), `BT_NIMBLE_PRINT_ERR_NAME=n` (a debug
feature), non-P-256 curves (WPA3), newlib nano printf (`%f`, `%llx` and
`PRId64` are used), scanf and `strtod` removal (pulled in by `tzset` and
`strtof`), font symbol stripping and compressed fonts (regenerated assets or
render cost), and M5Unified IMU, PMIC and touch drivers (runtime probed, no
macro). The NimBLE services, error string, LVGL widget and compiler options
already cost nothing.

`tools/stack_budget.py` fix found here: an `entry` after alignment padding
can be misdecoded, and the 0x1e-byte `config_get_wifi_task_stack_size` took
the calls of the unnamed blob function behind it. The headless WiFi task then
reported three unbounded association cycles. The walk now stops at the
`objdump -t` symbol size until the next decoded `entry`, with a regression
test.

Before is master, except the two StickC release rows, which already include
the SD and font changes. Debug rows are master.

| Image | Before | After | Slot |
|---|---:|---:|---:|
| m5stick-c | 1,562,925 | 1,490,037 | 1,740,800 |
| m5stick-c-plus | 1,589,793 | 1,540,097 | 1,740,800 |
| m5stack-core | 1,691,621 | 1,613,277 | 1,740,800 |
| m5stick-s3 | 1,984,333 | 1,847,137 | 3,145,728 |
| m5stack-core2 | 1,964,637 | 1,898,081 | 6,291,456 |
| waveshare-s3-eth | 1,790,793 | 1,696,065 | 6,291,456 |
| esp32-s3-headless | 1,846,417 | 1,758,649 | 3,145,728 |
| m5stick-c-debug | 1,760,585 | 1,588,353 | 1,740,800 |
| m5stick-c-plus-debug | 1,761,261 | 1,637,797 | 1,740,800 |
| m5stack-core-debug | 1,810,109 | 1,719,453 | 1,740,800 |

`m5stack-core-debug` fits again with 21,347 bytes free. It stays a
workflow-dispatch opt-in here; making it the mandatory Core debug profile
again is a separate CI change. Serial output and the crash-log tail under
Log V2 are not yet verified on hardware (sim-only mode).

## Baseline: regenerated release sdkconfigs

State: implemented, as the clean baseline for PR 8 config tuning.

Every firmware build rewrote the committed sdkconfig files, which left the tree
dirty (the flash readiness gate refuses a dirty tree) and the seven files
inconsistent with each other. This commits what the pinned ESP-IDF 5.5.3
confgen writes for m5stick-c, m5stick-c-plus, m5stack-core, m5stack-core2,
m5stick-s3, waveshare-s3-eth and esp32-s3-headless:

- deprecated aliases follow their real options (`REDUCE_PHY_TX_POWER`, the
  StickS3 `NIMBLE_MEM_ALLOC_MODE`, `MAIN_TASK_STACK_SIZE`);
- options hidden by disabled dependencies are no longer written;
- the `# default:` annotations that only four files carried are gone;
- the StickS3 static RX comment is dropped; plan 304 item 5 keeps its reason.

The effective configuration is unchanged, and a second build regenerates the
files byte for byte. Deviation: none. PR 8 makes its tuning changes against
this baseline, and CLAUDE.md now says to keep setting rationale in plan docs,
because regeneration strips comments.

## Fix: no deque allocation on an idle UI tick

State: implemented, found while building the PR 4b sanitizer job.

`Scan::processPendingCallbacks()` and the simulator request queue run on every
UI tick and built a `std::deque` before checking for work. libstdc++, which the
device uses, allocates the deque's map and a 512-byte node in that constructor.
macOS libc++ does not, so only the Linux simulator showed it: the counted heap
read 1,088 bytes at idle and `memory-counted-camera-connect` failed. gdb on the
Linux build attributed every idle counted allocation to these two sites. Both
now check for pending work under their lock first. The Linux ASan build reads 0
counted bytes at idle and passes the scenario; the macOS e2e suite is unchanged.

## Fix: the esp-mqtt worker stack overflow

State: implemented, found by the PR 4a stack walk before that PR merged.
`MQTT::eventHandler` runs on the esp-mqtt client task, which has a 3,072-byte
stack on plain MQTT since #407. The handler held a 2,348-byte
`queued_event_t` on that stack (a 2,384-byte frame), and the walk through
`esp_event_loop_run` reached 4,352 bytes. Release builds have no stack
watchpoint, so an overflow would corrupt memory silently.

The handler now fills `m_Incoming`, a copy the owner allocates with the event
queue, in PSRAM when the queue is there. It is never freed, because a stopped
client may still deliver a late callback, and a mutex covers overlapping
clients. Without PSRAM the start gate reserves it with the queue
(`EVENT_STORAGE_BYTES`), while the largest-block floor stays the queue alone,
since the two are separate blocks. The walk now reports 2,560 of 3,072 on the
StickS3. No hardware retest yet.

## PR 4b: simulator sanitizers and the permutation assertion

State: implemented.

- The `sim-sanitizers` CI job builds the simulator with
  `FURBLE_SIM_SANITIZE=address,undefined` on Linux and runs the certified e2e
  suite with LeakSanitizer on. The full suite takes about six minutes.
- On the first full run, every UBSan report came from LVGL or M5GFX:
  function-type casts, null plus zero, packed misaligned members, a negative
  shift and an infinite float cast. LeakSanitizer reported two leaks: M5GFX's
  SDL frame buffers, the only one in linked code, and the sanitizer runtime's
  own symbolizer (`__sanitizer::Symbolizer::PlatformDemangle`), which keeps
  its demangled names. `sim/ubsan.supp` and `sim/lsan.supp` name each site and
  its reason.
  No furble frame is suppressed.
- Three virtual camera peers used `std::recursive_mutex` without
  `<mutex>`. That compiled only through libc++ transitive includes, so the
  simulator did not build on Linux at all.
- Permutations asserted `heap.free >= 0` on an unsigned value. They now assert
  `heap.alloc_failures 0`; exhaustion already aborts the run with status 3.
  The permutation manifest and its `config-matrix.txt` template name the same
  assertion, so the coverage gate describes the executable check.

Deviations:

- Sim pthread stack sizing from a host factor is dropped. Host frame sizes
  change with the build flags (ASan inflates them severalfold), so a
  factor-sized stack would report false overflows. `tools/stack_budget.py`
  (PR 4a) is the stack evidence.
- A real permutation floor waits for measured per-board seeds. The derived
  seeds are ceilings, about 144 KB above the measured StickS3 figure, so any
  floor checked against them proves little.
- The Linux run found that libstdc++ allocates in the `std::deque`
  constructor, as the device does, while macOS libc++ does not. Two per-tick
  deques followed: production `Scan::processPendingCallbacks` and the
  simulator request queue. #422 fixed both.

## PR 4a: task stack budget from the compiler call graph

State: implemented. Every firmware object is compiled with
`-fcallgraph-info=su`. `tools/stack_budget.py` merges the `.ci` call graphs
and walks each task entry in `tools/stack_budget.json`, adding the Xtensa
port overhead (interrupt frame plus coprocessor save area, 288 bytes on ESP32
and 512 on ESP32-S3). Firmware CI fails a task whose resolved worst case
exceeds its stack. `docs/stack-budget.md` has the per-board table; every task
passes on all seven envs.

The flag does not change the image: a StickS3 build with and without it
differs only in `app_elf_sha256` and the trailing image hash, both of which
cover the ELF's debug info.

Phase 1 exit, MQTT owner: replaying the 6 KiB owner fails (7,840 of 6,144 on
the StickS3) with no scripted constant.

Deviations:

- The plan asked for `-fstack-usage` plus objdump. `-fcallgraph-info=su`
  gives frames and call edges for everything compiled here. Prebuilt ESP-IDF
  libraries have no `.ci`, so an ELF pass reads their `entry a1, N` frames and
  `call8` or `l32r`/`callx8` edges from the disassembly, and skips every
  symbol that a `.ci` already describes.
- The sim pthread stack sizing, the real permutation floor, the component
  check against derived charges and the sim ASan/UBSan/LSan job move to PR 4b
  to keep this review small.
- Indirect calls are followed only where a manifest rule resolves them: LVGL's
  dispatchers by callback signature, and the `esp_event` loop by the handlers
  registered on it. A rule may be scoped to tasks; it then replaces the
  unscoped rule for that caller on those tasks. `main` and `nimble_host` keep most of their depth behind
  unresolved virtuals and callbacks, so their numbers are lower bounds. The
  8 KiB StickS3 main overflow is not reproduced by the walk; its evidence stays
  the hardware high-water mark.
- Post-merge follow-up (`fix/stack-budget-review`): recursion and unbounded
  `alloca`/VLA frames now fail a task unless the manifest cites a bound
  (`recursion_bounds`, `dynamic_bounds`). `main` records its LVGL cycles as a
  known limit. The ELF pass drops a literal once its register is rewritten,
  which removed 299 wrong edges on the StickS3. The `esp_timer` task is
  checked. The gate found cJSON's 1,000-level default nesting on the MQTT and
  HTTPS parsers; `CJSON_NESTING_LIMIT=8` bounds it. The
  `Preferences::get<std::string>()` VLA is gone.

Findings for Phase 2:

- `MQTT::taskStep` and `MQTT::processLifecycleEvents` each hold a stack copy
  of `queued_event_t` (2,400-byte frames). One owner-task buffer would remove
  about 4.6 KB of depth, enough to shrink the 10 KiB internal owner stack.
  Done in the 2026-11-13 re-analysis; the stack cut stays hardware-gated.
- The WebUI supervisor has 80 bytes of resolved headroom on the Waveshare and
  headless builds (2,992 of 3,072) and 320 on the StickS3.
- The companion task has 288 bytes on the Waveshare and headless builds.
- Fixed in #424: the WiFi event handler ran NVS and SNTP on the 2,304-byte
  default event loop task (`sys_evt`, 2,864 bytes on Waveshare and headless).
  After the fix it is 2,096 there and 1,632 to 1,856 elsewhere.

## Fix: no NVS on the default event task

State: implemented, found by the PR 4a stack walk once it covered the default
event loop task (`sys_evt`, `CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE` 2,304
bytes on every board).

The WiFi event handler read the NTP setting and started SNTP on `GOT_IP`,
persisted the remembered access point there, and erased it after a failed
direct join, all on that task. The NTP setting read alone, through
`Preferences::begin()` and the NVS namespace lookup, walked to 2,864 bytes on
the Waveshare and headless builds and 2,288 on the StickS3.

The handler now updates the in-memory access point state and queues the save,
the erase and the NTP start under `g_StateMutex`. The WiFi worker, with 4 KiB,
runs them at the top of its loop and before each retry. A newer save or erase
cancels the older one, so only the latest outcome is persisted. A host test
proves `GOT_IP` opens no NVS and starts no SNTP, and that the worker then does
both exactly once.

## Fix: no SDL3 dialog from the macOS simulator

Six simulator runs on macOS stopped on a blocking "Fatal error! Cannot
continue! Failed loading SDL3 library." dialog. Homebrew's `sdl2` 2.32 is
sdl2-compat. Its library initializer dlopens SDL3 through its own rpath and
shows that dialog, then aborts, when the load fails. No environment variable
suppresses it, and a headless gate run then hangs on a GUI window until its
timeout. The failing binaries were already deleted, so the load failure could
not be reproduced; SDL3 resolves in every normal run.

The fix does not depend on the cause. `sim/build.sh` and `sim/CMakeLists.txt`
link `libSDL3.dylib` directly with `-needed_library` on macOS. dyld maps SDL3
at launch, before the sdl2-compat initializer runs, and its dlopen returns the
loaded image. `DYLD_PRINT_LIBRARIES` shows SDL3 mapped once. If SDL3 cannot be
loaded, dyld stops the launch with an error on stderr, which the gates report.
Linux and CI link real SDL2 and are unchanged. A macOS build without SDL3
keeps the plain SDL2 link only for a real SDL2. When `libSDL2.dylib`
resolves into sdl2-compat and no SDL3 is installed, `build.sh` exits and the
CMake configure fails, each naming `brew install sdl3`, because that binary
could only fail at launch through the dialog.

## Fix: clang-format drift on master

The PlatformIO CI clang-format job failed on master `e66e8807` with 44
violations in 12 files: `sim/ui_buttons.cpp` and 11 host tests and shims.
pre_review had no formatting gate, and the CI job is the only check, so
merged PRs carried the drift. This fix reformats those files with clang-format
21. Most hunks are line wrapping. Three boundary tests also get their includes
sorted, so the linked-boundary suite and the affected host tests were rebuilt
and run.

`tools/check_format.py` now runs clang-format 21 on the C and C++ files a
branch changes, under the same directories and suffixes as the CI step.
`pre_review.py` runs it, so the pre-push hook and `pre-review.yml` catch a
formatting failure before merge. A missing or non-21 clang-format fails the
gate with the install command. A test pins its directory and suffix list to
the CI step.

## Fix: the coverage job lost its compiler-rt runtimes

`Coverage floor` failed on every master run from `e8ce6184`. The host configure
first stopped at the fuzz sanitizer probe from PR 12 (#437). With that probe
bypassed, the link showed the real cause: `libclang_rt.profile` and the ASan
runtimes are missing from `/usr/lib/llvm-18`. The workflow installs
`clang-18` with `--no-install-recommends`, and current Ubuntu packaging moves
compiler-rt into `libclang-rt-18-dev`, which `clang-18` only recommends. The
probe failure was a symptom, not a reason to build unsanitized.

`coverage.yml` now installs `libclang-rt-18-dev` and checks that the profile
runtime exists before building. The pinned clang major and the floor are
unchanged. `docs/coverage.md` lists the package for local runs.

With the runtimes back, the run reached the profile check and found 17 host
tests that wrote no raw profile, all `boundary-*`. `tests/host/CMakeLists.txt`
gives each test its own `LLVM_PROFILE_FILE` in a loop over the tests already
registered, and the boundary tests were added below that loop. The job had
not run on master since September, so nothing noticed. The loop now sits last
in the file and appends to each test's environment, so
`boundary-companion-gatt` keeps its `FURBLE_SIM_PREFS`. A test fails if any
`add_test` follows the loop.

The next run left one test, `boundary-headless-service`, with an empty raw
profile. It runs the production `app_main` and must leave from inside the
never-returning service loop, so it calls `std::_Exit`, which skips the exit
handler that writes the profile. Under coverage, CMake now defines
`FURBLE_HOST_COVERAGE`, and the test calls `__llvm_profile_write_file()`
before `std::_Exit`. A local coverage build writes a 41 KB profile for it.

The run after that merged no profiles: `boundary-sd-full` wrote a truncated
one. The test simulates a full card with `RLIMIT_FSIZE` and set both the soft
and the hard limit. An unprivileged process cannot raise a hard limit again,
so its `(void)` restore failed silently and the profile written at exit was
cut off. The test now lowers only the soft limit, restores the original pair
and checks that the restore succeeds.

With every profile merging, the floor check ran for the first time since
September and failed one file: `src/FurbleConsole.cpp` at 88.64% against its
89.08% floor. `crash last` with a retained record had never been tested, so
the lines that print it, including the failed-allocation fields from PR 5,
were uncovered. The console stub now lets a test install a record, and the
console test checks every printed field with and without a failed
allocation. The console reaches 89.26% locally. The floor is not lowered.

## Fix: CI re-enable, 2026-11-13

State: implemented on `ci/master-green`. GitHub Actions was disabled on the
fork from 2026-10-21, so the plan 314 PRs of that window merged with no CI.
Three of their gates failed on the first run. See `plans/95-engineering-lessons.md`
for the full incident.

- PR 12, ASan and UBSan host tests: `gpx-writer` failed only there. GPX::open()
  formats its path into 64 bytes, and the test sandbox was the absolute
  build-tree path. The plain tree truncated silently and the test truncated its
  expectation the same way; the sanitized tree is deeper, so the path was cut
  inside the directory name. `GPX::open()` now sizes the buffer from
  `FURBLE_GPX_DIRECTORY` plus the widest name the point fields can print, and
  fails the open on a truncated path. On the device that is 37 bytes instead
  of 64. The test keeps its long absolute sandbox as the regression check, and
  the coverage workflow no longer needs a short build directory.
- PR 6, `memory-pressure-mqtt-shed`: the paused figure of 8,497 was measured on
  macOS. Linux read 8,457 on arm64 and 8,441 on x86_64. The host MQTT
  transport allocated its adapter object, strings and reconnect thread on the
  owner task, and the counter charged them as device memory, so their host
  sizes leaked into the model. Every libmosquitto call and the adapter's own
  objects now run inside a `HostAllocScope`. In their place
  `esp_mqtt_client_init()` charges what the pinned esp-mqtt allocates
  (`components/mqtt/esp-mqtt/mqtt_client.c`): the 248-byte client and 160-byte
  config storage (sizes from the StickS3 firmware DWARF) and the in and out
  buffers FurbleMQTT configures, 1,536 bytes each, so 3,480 bytes. Destroy
  releases them. The sim had never charged them. The firmware stops and
  destroys the client on a memory pause, so the paused reading rises from
  8,497 to 11,977 (worker plus init allocations) and still sits between the
  RED floor and the RED exit, which keeps the check that such a reading holds
  RED. The scenario is reseeded 4,152 bytes higher so boot and the squeezed
  level keep their old figures. Smaller esp-mqtt allocations (URI strings,
  outbox, transport list) are not modelled.
- PR 4b, sim-sanitizers: every scenario failed with a signed overflow in
  M5GFX `Panel_sdl::_update_scaling()`. Under the dummy video driver
  `SDL_CreateRenderer` returns NULL, `SDL_GetRendererOutputSize` never writes
  its outputs, and M5GFX divides by uninitialized stack ints. clang 18 made
  that an infinite float, which the old `float-cast-overflow` entry
  suppressed; clang 21 on ubuntu-26.04 made it a signed overflow. The
  simulator now sets `SDL_HINT_RENDER_DRIVER=software` before
  `Panel_sdl::setup()` when the video driver is dummy or offscreen, so the
  renderer exists and its size is real. The `float-cast-overflow` suppression
  is removed. An explicit `SDL_RENDER_DRIVER` in the environment still wins.
  A live renderer exposed one more M5GFX lifetime gap: `Panel_sdl::close()`
  never destroys it, and LeakSanitizer reported its 768 bytes in every
  scenario. The SDL lifecycle shim (`sim/shim/FurbleSDLWrap.h`) now routes
  `SDL_CreateRenderer` and `SDL_DestroyRenderer` through
  `sim/sdl_lifecycle.cpp`, which destroys any renderer still live before
  `SDL_Quit`. No leak suppression was added.
- PR 4b, the same job: with the M5GFX report gone, every scenario then stopped
  on an LVGL `function` report that `sim/ubsan.supp` names. The LVGL entries
  were written against `managed_components/lvgl__lvgl/src/...`, but CI clones
  LVGL into `sim/.pio/libdeps/sim/lvgl/src/...`, so they never matched there.
  A pattern matches anywhere in the path, so the entries now start at
  `lvgl/src/`, which covers both layouts. The suppressed sites are unchanged.

## Fix: deep-sleep scenarios that assumed a trusted clock

The intervalometer deep-sleep gate (`sim/scripts/run-deep-sleep.sh`) landed on
2026-11-01, during the Actions outage, and never ran green in CI. Its `stale`,
`late` and `stable-id` scenarios assumed a trusted wall clock at boot. The
deep-sleep review fix the same evening made `trustedWallClock()` reject an
NVS-restored clock, because that sample does not advance across power-off.
The StickS3 has no RTC chip, so the M5PM1 timer is the authority: a timed-wake
resume waits `RESUME_WAKE_MARGIN_S` (15 s) from boot and then shoots, whatever
the record's wake time says. This is the documented firmware policy, and a
probe showed the interval timer behaving exactly so; the scenarios were wrong.

`stale` and `late` now assert that wait and the following shot, and
`stable-id` keeps its camera-selection check with a finish bound that covers
the margin. Rejecting a stale record, or firing a late one at once, needs a
battery-backed RTC sample at boot, which the simulator does not model; that
coverage gap is issue #455. The gate passes 3 of 3 runs in an
Ubuntu 24.04 container.

## Follow-up: firmware clang-tidy reached host headers and vendored checks (#463)

State: implemented.

Any PR touching a header that `FurbleCompanion.cpp`, `FurbleCompanionService.cpp`,
`FurbleGPS.cpp` or `FurbleUI.cpp` include failed `cppcheck and clang-tidy` with
"could not compile" on both firmware databases. #465 hit it through
`FurbleGPS.h`. There were two causes, and neither was the code.

- m5stick-c: clang on Linux appends `/usr/local/include` and `/usr/include`
  even for the bare `i686-unknown-none-elf` target. newlib's `limits.h` ends in
  `include_next`, which went through clang's builtin `limits.h` into glibc's,
  and glibc's needs `__GLIBC_USE`. `tools/firmware_compile_db.py` now adds
  `-nostdlibinc`, which drops those two directories and keeps clang's builtin
  headers. Measured in the Ubuntu 24.04 image with clang 18.1.3: the search
  list loses exactly `/usr/local/include` and `/usr/include`, and
  `#include <limits.h>` stops at the builtin header.
- m5stick-s3: nothing failed to compile. `.clang-tidy`'s `HeaderFilterRegex`
  `(src|lib/furble|include|sim)/` is unanchored, so it matched the `src/` in
  `.pio/libdeps/m5stick-s3/M5GFX/src/lgfx/...`. M5GFX's checks ran under
  `WarningsAsErrors` and clang-tidy exited 1. The gate's "did it compile" test
  read every line containing ` error: `, and a quoted M5GFX source line,
  `failure(E2&& error)`, counted as a real error. The gate now passes
  `--header-filter` anchored to the checkout, relative or absolute, and reads
  only diagnostic lines (`file:line:col: error:`). With Homebrew clang-tidy 23
  on the StickS3 database, `FurbleGPS.cpp` went from exit 1 to exit 0 with no
  findings, and a planted owning-memory violation in `include/FurbleGPS.h`
  was still reported.

Removing the M5GFX noise exposed one real finding in a file those runs
analyse: `cmdHeap` used `strcmp` as a bool. It now compares with `!= 0`.
`tests/test_check_static_analysis.py` covers the anchored filter, its use on
the command line and a quoted source line; all three fail against the old
tool. `tests/test_firmware_compile_db.py` asserts `-nostdlibinc`.

The `strcmp` fix rewrote a line holding the console literal `"trace"`, and
`tools/check_pr_hygiene.py` failed it for not updating the console docs. A
change that adds and removes exactly the same string literals in
`FurbleConsole.cpp` now warns instead of failing; any changed literal still
fails. `tests/test_check_pr_hygiene.py` covers both.

The pre-push review found two holes in the first anchored filter. CMake keeps
`..` in include paths, so the host database reaches headers as
`tests/host/../../include/X.h`, which no longer matched, and those headers
would have gone unchecked without a word. The simulator database's
dependencies live under `sim/.pio/libdeps/sim/`, which still matched through
`sim/`. The filter now accepts plain segments followed by `..` steps before
`src/`, `lib/furble/`, `include/` or `sim/`, and refuses `sim/` followed by a
dot. Homebrew clang-tidy 23 on a small tree reported a planted finding in
`tests/host/../../include/a.h` and suppressed the same finding in
`sim/.pio/v/src/v.h`.

Review of #466:

| # | Finding | Outcome | Evidence |
| --- | --- | --- | --- |
| 1 | Copilot, `tools/check_pr_hygiene.py:614`: comparing the file's sorted literals lets a swap of two output strings, or a string moved to another command, through as a warning. | Fixed. Each string-bearing line must keep its literals, in order, at its own position, where new line m replaces old line n when m equals n plus the lines added before m minus those removed before n. The same check now also decides a whitespace-only change, which used sorted lines and had the same hole on master. | Tests for a swap and for a move to another hunk fail, and fail against master's checker too; the in-place `strcmp` rewrite still only warns. The rule treats one contiguous replaced block as one place, so a string moved between branches inside a single block still only warns, as it did on master. |
| 2 | Copilot, `CONTRIBUTING.md:235`: the workflow change must also update `CLAUDE.md` and `AGENTS.md`, and the touched `src/` and `plans/` directories need their `CLAUDE.md` updated. | Fixed. `CLAUDE.md` and `AGENTS.md` describe `-nostdlibinc`, the anchored header filter and the console rule. `src/CLAUDE.md` asks for explicit `strcmp` comparisons, and `plans/CLAUDE.md` records the follow-up section convention. | `CLAUDE.md`, `AGENTS.md`, `src/CLAUDE.md`, `plans/CLAUDE.md` |

## Follow-up: the heap model ignored the capability set

State: implemented on `sim/heap-caps`. Simulator only, no hardware was flashed
or measured. Every value below comes from the pinned ESP-IDF 5.5.3 source
(`framework-espidf` 3.50503.0, pinned at `platformio.ini:13`).

### Reason

PR 2 of this plan taught `sim/heap_model.cpp` to distinguish a PSRAM pool from
the internal pool, but only the charging path learned it. Three defects
remained in the capability handling.

- `sim/shim/esp_heap_caps.h` defined five `MALLOC_CAP_*` bits. The pinned
  `components/heap/include/esp_heap_caps.h` lines 29 to 51 defines
  twenty-two. A firmware or host test that names `MALLOC_CAP_EXEC`,
  `MALLOC_CAP_IRAM_8BIT` or `MALLOC_CAP_RETENTION` did not compile in the
  simulator at all.
- `furble_sim_heap_minimum()` discarded its argument and returned the internal
  watermark. `heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM)` therefore
  reported internal RAM, and no caller could get the PSRAM watermark. Free and
  largest only special cased the PSRAM bit, so a `MALLOC_CAP_DEFAULT` query
  reported internal RAM alone.
- `heap_caps_malloc(size, MALLOC_CAP_DEFAULT)` charged the internal pool only.
  On the board it can also come from PSRAM.

### The rule, from the pinned source

Priority order of the modelled ESP32-S3, quoted from
`components/heap/port/esp32s3/memory_layout.c:62-66`: DIRAM carries
`MALLOC_CAP_DEFAULT` at priority 0, DRAM at priority 1, and SPIRAM carries
`MALLOC_CAP_DEFAULT` only at priority 2 in that table.
`components/esp_psram/system_layer/esp_psram.c:470` registers the heap that
`esp_psram` actually adds as
`{MALLOC_CAP_SPIRAM | MALLOC_CAP_DEFAULT, 0, MALLOC_CAP_8BIT | MALLOC_CAP_32BIT | MALLOC_CAP_SIMD}`,
so `MALLOC_CAP_DEFAULT` is in PSRAM's first slot too. The priority table governs
allocation order; the `heap_caps_get_*` queries match differently, through
`get_ored_caps()` over a heap's whole prioritised set (`heap_private.h`, used at
`heap_caps.c:73`), which is why a `MALLOC_CAP_DEFAULT` query sums both pools on
the device. The model reaches the same answer from the priority table. So:

- A set naming `MALLOC_CAP_SPIRAM` is served by PSRAM alone.
- A set naming `MALLOC_CAP_INTERNAL` is served by internal RAM alone.
- A set naming only `MALLOC_CAP_DEFAULT` is served by internal RAM first and
  PSRAM second.
- The query functions aggregate over the matching regions.
  `heap_caps_get_free_size()` and `heap_caps_get_minimum_free_size()` sum them
  (`components/heap/heap_caps.c:277-287` and `:289-299`), and
  `heap_caps_get_largest_free_block()` takes the maximum
  (`components/heap/heap_caps.c:380-381`, the maximum inside
  `heap_caps_get_info()` which starts at line 367 and is reached from
  `heap_caps_get_largest_free_block()` at line 301).

`malloc()` is a different entry point with a different rule, and the model
already matched it. `heap_caps_malloc_default()` reads
`malloc_alwaysinternal_limit` (`components/heap/heap_caps.c:97`, read at
line 109), which
`esp_psram.c:135` sets to `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL` once PSRAM is
up. All four PSRAM sdkconfigs pin 4096 (`sdkconfig.m5stick-s3:1600`,
`sdkconfig.esp32-s3-headless:1600`, `sdkconfig.m5stack-core2:1392`,
`sdkconfig.waveshare-s3-eth:1594`). A request of 4096 bytes or less tries
internal first, a larger one tries PSRAM first, and either falls back to the
looser `MALLOC_CAP_DEFAULT` retry at `components/heap/heap_caps.c:124`. That is
exactly what the `caps == 0` branch of `heapCountedAllocCaps()` already does, so
it was not changed. Only the explicit `MALLOC_CAP_DEFAULT` path was wrong.

### Files

| File | Change |
| --- | --- |
| `sim/shim/esp_heap_caps.h` | All twenty-two `MALLOC_CAP_*` bits, with the source header and line range cited in the comment. |
| `sim/heap_model.cpp` | `capsPools()` names the pools a set may draw from. `furble_sim_heap_free()`, `furble_sim_heap_largest()`, `furble_sim_heap_minimum()` and `furble_sim_heap_fits()` all use it. `heapCountedAllocCaps()` serves an explicit `MALLOC_CAP_DEFAULT` from internal RAM first and PSRAM second. `takeExternalLocked()` centralises the PSRAM draw and keeps its watermark. |
| `sim/heap_model.h` | Declares `heapPsramMinimumFree()`. |
| `tests/host/sim_heap_caps_test.cpp` | New host target `sim_heap_caps_test`, wired into `tests/host/CMakeLists.txt`. `static_assert`s pin all twenty-two bit values, and the run pins the caps filtering, the default routing, an explicit `MALLOC_CAP_DEFAULT` baseline block, the empty caps set and one over-reported set. |
| `sim/CLAUDE.md` | Corrects the sentence that said `MALLOC_CAP_DEFAULT` without the PSRAM bit charges the internal pool. |

Two figures were left alone on purpose, so the memory scenarios keep their
numbers. `heap.minimumLargest`, which `mem.high_water_largest` reports, already
mixes the internal and PSRAM largest blocks and is fed at different call sites.
`takeExternalLocked()` therefore never touches it, and each caller keeps its own
line. `heapBaselineBlock()` still reports a baseline `MALLOC_CAP_DEFAULT` block
as internal, because a baseline block is uncharged and the flag only decides
where a later refund lands.

### Determinism

The argument is structural, not a list of call sites. Master's three query
functions, its `fits()` test and its explicit-caps allocation branch each asked
one question, `(caps & MALLOC_CAP_SPIRAM) != 0`, and used the PSRAM pool when
it was set and internal RAM when it was not. The first two branches of `capsPools()`
ask exactly that bit first and then `MALLOC_CAP_INTERNAL | CAPS_INTERNAL_ONLY`,
so a set that names `MALLOC_CAP_SPIRAM`, or that names `MALLOC_CAP_INTERNAL` or
an internal-only bit, returns the pool master returned. Only a set built
entirely from bits both pools carry, `MALLOC_CAP_DEFAULT`, `MALLOC_CAP_32BIT`,
`MALLOC_CAP_8BIT` and `MALLOC_CAP_SIMD`, or the empty set, reaches the third
branch, and for those master returned internal RAM alone. The firmware's
`MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT`, `MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT`,
`MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL` and `MALLOC_CAP_DMA` sets all name a
first-or-second-branch bit, so they cannot move whatever else they carry.

`sim/shim/esp_system.h:50-58` still asks for
`MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT`, so `esp_get_free_heap_size()` and
`esp_get_minimum_free_heap_size()` keep their old answer too; the follow-up
below records why that one was deferred rather than fixed here.

One movable set exists in the firmware. It is the second set of
`src/FurbleUI.cpp:123`,
`heap_caps_malloc_prefer(bytes, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_DEFAULT)`.
Set one names `MALLOC_CAP_SPIRAM` and cannot move. Set two is reachable only
after set one's `furble_sim_heap_fits()` test has failed, and the new PSRAM
fallback in `heapCountedAllocCaps()` repeats that identical predicate against
the same pool state, so it cannot succeed where set one just failed. Internal
RAM is still charged first, which is what master charged. The outcome is
unchanged.

### Verification

- `cmake -S tests/host -B /tmp/furble-build -DCMAKE_BUILD_TYPE=Debug`, then
  `cmake --build . --target sim_heap_caps_test sim_webui_memory_model_test sim_scheduler_test`.
- `./sim_heap_caps_test` prints `sim heap caps: PASS`, exit 0.
- `./sim_webui_memory_model_test` prints `sim webui memory model: PASS`,
  exit 0. That is the pre-existing target that links `sim/heap_model.cpp`.
- `./sim_scheduler_test` exits 0. It also links `sim/heap_model.cpp`.
- `python3 tools/pre_review.py --base origin/master` passes all ten gates.
- The simulator scenario suite was not run. It needs LVGL 9.4.0
  (`sim/platformio.ini:12`) and LVGL is not installed here: the only `libdeps`
  directory on this machine holds M5GFX, M5PM1, M5Unified and TinyGPSPlus.

### What the model over-reports

Three different errors. No caller hits any of them today.

`MALLOC_CAP_RETENTION` is over-reported, not zero on the device. It is a DIRAM
capability (`components/heap/port/esp32s3/memory_layout.c:45`), and each heap
takes its type's whole caps array (`components/heap/heap_caps_init.c:139` and
`:228`), so the device answers with the DIRAM free size. The model answers with
its one merged internal pool, which is DIRAM plus the DRAM and RTC share.

`MALLOC_CAP_RTCRAM` is over-reported the same way and was missing from this
list. The S3 registers RTC fast memory as its own type row
(`memory_layout.c:66`, caps `MALLOC_CAP_RTCRAM`) and its own 8 KiB region
(`memory_layout.c:106`), so the device answers with that region's free size. The
model answers with the merged internal pool, which contains none of it. The
retrospective review of #472 found the omission: `MALLOC_CAP_RTCRAM` is in
`CAPS_INTERNAL_ONLY`, so it takes the internal branch and never reaches PSRAM,
but this section claimed two error classes and had three.

A capability set that no heap carries returns zero on the device and resolves
to a pool here: `MALLOC_CAP_SPIRAM` together with `MALLOC_CAP_INTERNAL`,
`MALLOC_CAP_TCM`, `MALLOC_CAP_IRAM_8BIT`, `MALLOC_CAP_CACHE_ALIGNED`,
`MALLOC_CAP_DMA_DESC_AHB`, `MALLOC_CAP_DMA_DESC_AXI`, `MALLOC_CAP_INVALID`,
`MALLOC_CAP_PID2` to `MALLOC_CAP_PID7`, and `MALLOC_CAP_EXEC`.
`MALLOC_CAP_EXEC` belongs in this group rather than the one above because its
only carrier is the IRAM type row (`memory_layout.c:64`) and the single IRAM
region is compiled out under `CONFIG_ESP_SYSTEM_MEMPROT_FEATURE`
(`memory_layout.c:85`), which every S3 sdkconfig sets. None of the other bits
appears in that layout at all.

`tests/host/sim_heap_caps_test.cpp` pins the `MALLOC_CAP_SPIRAM` plus
`MALLOC_CAP_INTERNAL` case so this section and the code cannot drift apart.

### Remaining risk

The caps model still has two pools, not the five memory types the SoC
registers. `MALLOC_CAP_EXEC`, `MALLOC_CAP_IRAM_8BIT`, `MALLOC_CAP_RETENTION` and
`MALLOC_CAP_RTCRAM` are answered from the internal pool because there is no IRAM
or RTC heap to
answer from, and the S3 boards enable `CONFIG_ESP_SYSTEM_MEMPROT_FEATURE`
(`sdkconfig.m5stick-s3:1685`), which drops `MALLOC_CAP_EXEC` from DIRAM
(`memory_layout.c:44-50`). The above determinism argument is a call-site audit,
not a scenario run, because LVGL is absent.

### Follow-up: two smaller gaps in this change

- The three query functions take two separately locked reads, one per pool
  (`furble_sim_heap_free()` calls `heapFree()` and then `heapPsramFree()`, and
  `furble_sim_heap_minimum()` the two watermarks). A two-pool `free` or
  `minimum` sum can therefore mix two instants if another device task charges
  the heap between them. Master had the same shape and no caller passes a
  set that reaches the third branch today, so nothing observes it. Taking one
  lock across both pools is the fix if a caller ever needs a coherent sum.
- `CAPS_INTERNAL_ONLY` and the `heap_caps_malloc_prefer()` inline in
  `sim/shim/esp_heap_caps.h` are unexercised. The host test calls
  `furble_sim_heap_fits()` directly and never passes a `MALLOC_CAP_DMA`,
  `MALLOC_CAP_EXEC` or `MALLOC_CAP_RETENTION` set, so the second branch's
  internal-only list has no direct coverage. The variadic prefer path has no
  host coverage either, because the weak `furble_sim_caps_alloc()` fallback in
  `sim/heap_model.cpp` allocates without charging the model, so a host test
  cannot see which pool it picked.

### Follow-up: `esp_get_free_heap_size()` still reports internal RAM only

State: not implemented, recorded instead. `sim/shim/esp_system.h:50-58`
answers `esp_get_free_heap_size()` and `esp_get_minimum_free_heap_size()` from
`MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT`. The IDF answers both from
`MALLOC_CAP_DEFAULT` (`components/esp_system/port/esp_system_chip.c:65-78`),
which this follow-up now makes mean internal plus PSRAM. Pointing the shim at
`MALLOC_CAP_DEFAULT` was reviewed and deferred, because a scenario plausibly
moves and the simulator suite cannot be run in this environment. The two
consumers are `src/FurbleUI.cpp:12495-12496`, which renders
`"Heap:\n%lu B, min %lu B"` into the About and Device info rows
(`src/FurbleUI.cpp:12500`, `:12503`), and `src/FurbleConsole.cpp:2662-2663`,
the `heap` and `heap_min` console lines. The StickS3 profile seeds 8 MiB of
PSRAM (`sim/hardware_model.cpp:1923-1925`, `:2337-2340`), so the rendered number
would grow from five digits to seven on the `about` page, and
`sim/scenarios/bughunt/page-matrix.txt:275`, `:280` and `:284` assert
`ui.cut_labels 0` there, which is "no label lost any of its own text". That
scenario runs on the 80x160 M5StickC panel, the tight one. No scenario asserts
the numeric value, and `ui.diag.about.heap yes` is a row-presence check, so a
move would come only from the layout. The work is to point the shim at
`MALLOC_CAP_DEFAULT` and re-run `page-matrix.txt` on all three panels before
choosing any expectation to update.

## Follow-up: plan 335 withdrew the control stack cut

State (2026-11-26): the `control` stack stays at 8,192 bytes. Plan 335 was
opened to cut it to 5,120 and an independent review withdrew the cut: the walk
it rested on did not follow the pure virtual `Camera::_connect()`, which is the
task's main job, so the row was a lower bound by 1,536 bytes on the ESP32
release boards and by 1,952 on `m5stick-c-debug`. The resolved row is 4,720 on
the ESP32 boards and 6,080 on `m5stick-c-debug`, which is 960 bytes over the
5,120 the cut created. `tools/stack_budget.json` now resolves that dispatch and
records the NimBLE pairing restart cycle as a known limit, so the gate measures
the path. The `control` bullet in this plan's hardware-gated list therefore
describes open work again: a `perf tasks` reading is still the evidence, and no
cut is proposed.

`main` was not cut either, and this plan's reason stands unchanged: the only
reading, the StickS3 in #398, leaves 3,020 bytes of 12,288, 24.58 percent,
under the 25 percent a cut needs, and it is a StickS3 reading on none of the
four boards a cut would change.

Nothing moves the derived boot heap, so `sim/coverage/board_heap.json` and the
`profile-*` floors in `sim/coverage/memory_budget.json` keep the values this
plan derived. Evidence and the per-env table are in
[335-stack-cuts.md](implemented/335-stack-cuts.md) and
[335-review-feedback.md](implemented/335-review-feedback.md).
