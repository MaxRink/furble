# AGENTS

This file is for coding agents. The full guide is `CLAUDE.md`; read it first.
Directory-specific rules live in the `CLAUDE.md` of each directory you touch
(`src/`, `include/`, `lib/furble/`, `lib/hal/`, `sim/`, `web-installer/`,
`components/icons/`, `plans/`).

## Review and merge gate

Do not merge a PR with an unresolved review thread. Every Copilot or human
finding must be fixed, or proven false or outdated with evidence, before merge.
Record it as fixed, already fixed, or a false positive in
`plans/NN-review-feedback.md`. Resolving a thread without a fix is not
acceptable. The online gate is
`python3 tools/check_review_threads.py --repo owner/name --pr N`; it fails
closed on API errors and is intentionally not part of the offline pre-review or
fork CI jobs. The remediation PR must pass it before merge.
The same gate fails when the PR head has no check runs, or any check is
still running or did not pass, so merging without CI is never silent. Actions
was off from 2026-10-21 to 2026-11-13 and PRs merged with no CI; see
`plans/95-engineering-lessons.md`. A PR whose paths no workflow covers (web-installer only, say) passes the
no-checks rule only with `--allow-no-checks "<reason>"`, which is printed.
That rule reads the workflow path filters at the PR base commit, from
`baseRefOid`, through the contents API, and never from the checkout: a clone
can be stale against the base. A PR that edits `.github/workflows/` never
qualifies for the override, because GitHub evaluates the pull request's own copy
of a workflow for its pull_request run and a base-only read cannot see a
broadened filter. A missing base oid, an API error, or a workflow that cannot be
fetched or parsed fails the gate. The checkout-reading local mode is a
test-only fallback: `--pr` is mandatory, so the gate never reaches it.

## Documentation mandate

Any PR that changes user-facing behavior, settings, console commands, supported
hardware, cameras, vendors, GPS units, boards, or the UI MUST update the matching
docs in the same PR. The doc surface to change-type mapping is the
"Documentation" section of `CLAUDE.md`. UI changes must also regenerate the
`docs/ui-walkthrough.md` screenshots with `sim/scripts/docs-capture.sh`.

A PR that changes behavior without its doc update is incomplete. Verify every doc
claim against the code, not against a plan doc.

CI trigger changes must keep validation workflows usable for stacked pull
requests. Keep pull request jobs path-filtered and read-only for fork safety,
keep the concurrency group every pull request workflow carries, and run
`python3 tools/check_ci_workflows.py` after changing workflow triggers. That
group is the workflow, the ref and a run key: `pull_request` collapses the key to
`shared`, so a newer head cancels the run it supersedes, and every other event
keys on `github.run_id`, so push, release tag, schedule and dispatch runs each
keep a private slot and are never cancelled. The run key is not optional: the
default `queue: single` replaces a pending run in the same group whatever
`cancel-in-progress` says, so a shared group would cancel master pushes. The ref
of a stacked pull request is its own merge ref, so a stack never cancels its
base. `tools/check_ci_workflows.py` asserts the exact group and
`cancel-in-progress` and rejects `queue` beside a cancellable run.
The pre-review gate is `python3 tools/pre_review.py --base origin/master`; run
it before pushing. It includes clang-format 21 on the changed C and C++ files, the coupling
ratchet, the datasheet citation gate, the documentation citation gate and the
simulator heap escape gate: a
per-file board guard, `M5.` call, `M5.getBoard()`
or public header ESP/NimBLE type count may not grow, and a reduction is locked
in with `python3 tools/check_coupling_ratchet.py --update`. The heap escape gate
(`tools/check_sim_heap_escape.py`) fails a bare `malloc`/`calloc`/`realloc`/
`free`/`strdup`/`strndup`, `pvPortMalloc` or `vPortFree` call in `src/`, `lib/`
or `include/`, because the shim includes the C library headers and such a call
would run on the host heap with no model charge. pre_review passes
`--base` to it, so `--update` cannot absorb growth over the base manifest.
When a source edit or a rebase moves cited lines, run
`python3 tools/remap_doc_citations.py` before the documentation citation gate;
`CONTRIBUTING.md` gives the revisions to pass.
`git config core.hooksPath .githooks` runs it from
`.githooks/pre-push` on every push; the tracked `.claude/settings.json` sets
that hook path for Claude Code sessions through `GIT_CONFIG_*` env vars. `pre-review.yml` runs the same scanners in CI, and
`host-sanitized.yml` runs every host test except the two ThreadSanitizer probes
under ASan/UBSan when C++ paths change; `main.yml` runs those probes.
The `sim-sanitizers` job runs the e2e suite under ASan, UBSan and LeakSanitizer
on Linux; `sim/ubsan.supp` and `sim/lsan.supp` hold only third-party sites.
On macOS, check a sanitized sim for its SDL3 `LC_RPATH` with `otool -l` before
running it; without it sdl2-compat shows a desktop dialog per process. The
sim-e2e S3 job runs `sim/scripts/run-env-order.sh`, which fails any setenv that
adds a variable while SDL is live (issue #283).
The pre-hardware fuzz budget is `python3 tools/check_fuzz.py --full
--host-build <dir> --mqtt-binary sim/build-mqtt/furble-sim`; the full corpus
artifact in `sim/coverage/fuzz_results.json` passes 11 targets, 145 seed runs
and 124,148 iterations with zero failures. Its fixed seeds live in `tests/fuzz/seeds.json`; the earlier MQTT
owner stack overflow and Home Assistant discovery OOM are fixed and carry
regressions. The flash-readiness gate below remains the authority.
Static analysis is `python3 tools/check_static_analysis.py --base origin/master`
with the host, simulator and firmware compile databases
(`tools/firmware_compile_db.py` for m5stick-s3 and m5stick-c);
`static-analysis.yml` runs it in CI. A source no database compiles fails.
The firmware databases add `-nostdlibinc` so clang never reaches the host's
`/usr/include`, and the gate anchors clang-tidy's header filter to the
checkout so vendored `.pio/libdeps` and `sim/.pio` headers stay out (#463).
The console doc-coupling rule in `tools/check_pr_hygiene.py` only warns when
each changed string line keeps its literals, in order, at its own position.
The simulator power gate uses the two-sided `tools/power-model/compare.py`
threshold; its default 10% value is compatibility policy, not calibrated
hardware noise. It also fails timer-fire and invalidated or flushed pixel drift
beyond `--activity-threshold` (default 25% plus an absolute slack); opt-outs
with a reason live in `tools/power-model/activity-optout.json`. Focused coverage
is `python3 -m unittest tests/test_power_compare.py`.
The Apple workflow's macOS app artifact is unsigned and test-only; it is
uploaded only after the macOS tests pass and includes checksum/provenance files.
The Apple package keeps one committed UI snapshot of the shipped Status section
body, compared in the existing `swift test` target on macOS only. Regenerate it
with `FURBLE_APPLE_SNAPSHOT_UPDATE=1` and review the PNG; the flag refuses to
run on CI, and a passing run prints the baseline path with the pixel deltas it
measured. `CompanionStatusListRowTests` counts the rows the app's `List` builds
for that section, because the snapshot renders the view outside a List.
Companion test coverage per app, per layer and per CI job is
`docs/companion-test-coverage.md`; it also lists the flows no automated test
reaches, so do not claim one of those is tested. The Android companion's
snapshot baselines under `companion/android/app/src/test/screenshots/` are its
only screenshots, and `FurbleGoldenCorpusTest` fails when
`tests/protocol/golden/` changes without the Android codec, so run
`make -C tests/protocol generate` and commit the fixtures with a firmware packet
change.
Release tags beginning with `companion-test-` skip firmware publication and
are reserved for companion testing; other release tags retain normal behavior.
All simulator scenarios are owned in `sim/scenarios/manifest.json`; run
`python3 tools/check_sim_scenarios.py` after adding, removing, or renaming one.
Run `sh sim/scripts/check-doc-tokens.sh` after changing scenario seeds; the
`sim-e2e` workflow runs it with the scenario check.
The built simulator preference ownership gate is
`sim/scripts/check-preferences-lifecycle.sh`; `sim-e2e.yml` runs it against the
fresh M5StickS3 binary.
The host TSAN wrapper is fail-closed; see `CONTRIBUTING.md` for its exact
completion marker and compiler-free contract command.
UI fuzz validation covers both touch and physical-button layouts on all three
panel binaries, using the same seeds and strict replay comparison.
UI screenshot CI selects `FURBLE_SIM_NO_TOUCH=1` and checks page identity before
every capture; its direct navigation routes do not certify physical input.
Memory-pressure scenarios seed `heap_internal_free` and
`heap_internal_largest` and assert the production WebUI and MQTT gates plus the
MQTT retry bounds. `sh sim/scripts/run-memory.sh` runs the MQTT subset against the optional
`FURBLE_SIM_MQTT=1` build with a closed local port, so no broker is required.
Crash-record scenarios use `crash-inject-panic` or `crash-inject-task-wdt`
followed by `restart`; the record is printed once on the next boot.
Every sdkconfig aborts on a failed allocation and the simulator does the same:
`SIM PANIC`, a panic record and exit status 3. `sh sim/scripts/run-panic-fixtures.sh`
certifies the abort fixtures with the default and `FURBLE_SIM_MQTT=1` binaries.
The seven fixtures cover a failed `heap_caps_malloc`, a failed icon malloc
without PSRAM, a PSRAM task stack on a board without PSRAM, a failed per-camera
task allocation during a connect, a task stack on a present but too small PSRAM
pool, a failed MQTT owner task and a failed MQTT client task on the retry.
A block freed twice aborts the same way (`SIM PANIC: heap block freed twice`),
which `sim-heap-caps-shim` certifies; see `plans/implemented/370-sim-memory-coverage.md`.
The simulator build force-includes the board's memory sdkconfig subset from
`tools/gen_sim_sdkconfig.py`. `tools/derive_sim_heap.py` derives each board's
boot heap ceiling into `sim/coverage/board_heap.json`, which the memory
profile seeds per board.
`tools/check_size_budget.py` fails a firmware build that outgrows its app slot
or the static DRAM or IRAM budget in `tools/size_budget.json`; firmware CI runs
it after every build, and the reproducible workflow covers `esp32-s3-headless`.
Each RAM budget keeps at least 512 bytes of headroom. Raise a budget with
`--write` and its reason in the PR.
`tools/stack_budget.py` checks each firmware task's worst-case stack from the
`-fcallgraph-info=su` call graph against `tools/stack_budget.json`; firmware CI
runs it after every build. A recursion or an `alloca`/VLA frame on a task's
path fails until the manifest cites a bound from source. The walk is exact
outside cycles, and every path to `abort` also pays the panic handler, which
runs on the task stack. An `infeasible_calls` edge cut needs a file:line
citation of its guard. `-debug` envs are checked against their own stacks
(`debug_stack_bytes`, `sdkconfig.debug`, `FURBLE_DEBUG_BUILD`). `platformio.ini` sets
`CJSON_NESTING_LIMIT=8`, which the cJSON bounds depend on. See
`docs/stack-budget.md`.
Hardware flashing is gated on the simulator. `sim/coverage/` holds the hardware,
crash, fuzz and permutation manifests; `tools/check_sim_coverage.py` validates
them and `tools/check_flash_readiness.py --ready` is the only authority for a
flash candidate. Run `python3 tools/check_sim_coverage.py --require-ready`,
`sim/scripts/check-hardware-quirks.sh`, `sim/scripts/run-memory-profile.py` and
the full permutation run before hardware.
`sh sim/scripts/run-boundary-conformance.sh` compiles the production headless
service loop and the IR, SD, feedback, W5500 Ethernet, CompanionGatt and WebUI
TLS/socket paths unchanged against peripheral doubles; those linked paths back
the boundary manifest entries. The fuzz harness publishes
`sim/coverage/fuzz_results.json` with
`python3 sim/scripts/run-fuzz-target.py --all`; every target must pass before
the readiness gate can pass. The committed manifests hold 206 modeled hardware
entries, 23 crash entries, 11 fuzz targets, 6,912 permutations and 13 memory
profile scenarios. `sh sim/scripts/run-boundary-conformance.sh` runs the 29
linked boundary ctest cases registered in `tests/host/CMakeLists.txt`. The
memory dumps are ignored generated evidence, so run
`python3 sim/scripts/run-memory-profile.py` before the final check. Hardware
validation is deferred in sim-only mode and #407 has not been hardware-retested;
see `plans/313-sim-only-status.md`.
Firmware line coverage is measured by `tools/coverage.py` and gated against
`tests/coverage_floor.json`. Coverage instrumentation is opt-in in both build
entry points (`-DFURBLE_COVERAGE=ON` for the host harness,
`FURBLE_SIM_COVERAGE=1` for `sim/build.sh`); never make it a default. Lowering a
floor needs a stated reason in the PR. The coverage job installs
`libclang-rt-18-dev` by name; `clang-18` only recommends it, and without it
neither the profile nor the sanitizer runtimes link.
Manual PlatformIO dispatches must run the complete firmware matrix. Do not
derive a comparison range from repository root commits.
Gate board-specific ESP-IDF component dependencies with a CMake profile
argument as well as a compiler define. Otherwise every board resolves those
components before conditional C++ compilation can remove them.

Development builds using `FURBLE_VERSION=dev` identify the checkout as
`dev+g<unambiguous-hash>` and append `.dirty` for tracked, staged, or
non-ignored untracked changes. Ignored-only changes stay clean. Explicit release
versions remain unchanged. See `CLAUDE.md` for build details.

`m5stack-cores3` (M5Stack CoreS3, not the SE) is built by CI with its `-debug`
variant but is not a release, Pages or web installer image until a unit has
run it; see `plans/393-cores3-port.md`.

S3 release images disable `CONFIG_SPIRAM_MEMTEST`; the S3 debug environments
merge `sdkconfig.spiram-memtest` back in. `waveshare-s3-eth-debug` also merges
`sdkconfig.full-diagnostics` to keep full assertions and logging over its plan
106 group A release config. The `boot timing` console command
prints the retained boot timeline. See `docs/boot-timing.md`.

Debug images also carry the end-of-stack watchpoint, heap tracing (`heap trace` console command) and log-only task watchdog
subscriptions for the MQTT, WebUI and companion loops (`FURBLE_TASK_WDT`).
Every debug env except the `m5stack-core-debug` OTA profile also
merges the stack protector (`sdkconfig.stack-protector`), whose 24 KB does not
fit that slot.
The 8 and 16 MB tables end with a 256 KiB `coredump` partition after `ota_1`,
which their debug envs fill on a panic (`sdkconfig.coredump-flash`).

The developer-only `m5stack-core-usb-debug` profile is USB-UART only and uses a
single factory app partition. Keep it out of release and web-installer
matrices. Normal CI builds two mandatory Core debug profiles: this one and the
dual-OTA `m5stack-core-debug`, which fits its OTA slot again after the plan 314
flash slimming. That profile compiles `LOG_LOCAL_LEVEL=ESP_LOG_VERBOSE` into
`src/` and `lib/` only (`build_src_flags` plus `pre:patches/furble_log_level.py`);
the USB profile keeps component DEBUG and VERBOSE output (plans/347). Returning a device from
the USB profile to dual OTA requires a USB partition-table reflash.

Single-board images set `M5GFX_BOARD` (`m5stick-c`, `m5stack-core`,
`m5stick-s3`); `post:patches/m5gfx_board.py` pins it in `M5GFX::autodetect`.
Images shared by two boards (StickC Plus/Plus2, Core2/Tough) must not set it.
`waveshare-s3-eth` pins `board_M5StampS3`, which has no M5GFX arm, so
`patches/m5gfx_board_noprobe.patch` returns it from the ESP32-S3 section
before the first probe and nothing drives the W5500 pins GPIO 9 to 14.
Assigning the pin alone did not suppress them; plan 352 records the defect.
The headless S3 profile stays unpinned because it may run on a StickS3.
The three LilyGO images also pin `board_M5StampS3` and answer the board row
from `Board::compiledProfile()`.

The three LilyGO environments are single-board images outside the release,
Pages and web-installer matrices, and none has run on a device.
`lilygo-tdeck` (octal PSRAM) and `lilygo-twatch-ultra` (quad PSRAM) are in the
`main.yml` firmware matrix with their `-debug` profiles, so CI builds all four
and checks them against `tools/size_budget.json` and `tools/stack_budget.json`.
`lilygo-tbeam-supreme` and its `-debug` profile are built only by
`reproducible.yml`, against the same two budgets. Each LilyGO `-debug` env
merges `sdkconfig.debug`, the stack protector, the PSRAM memtest and the flash
coredump. A LilyGO sdkconfig's PSRAM mode is a board fact: `lilygo-family` and
`board-profile-lilygo-*` read it and fail a facts or row pin on the memory SPI
lines that mode takes. All three pass `-DFURBLE_LILYGO=1` to CMake, which links
the facts, the shared I2C adapter on `esp_driver_i2c` and the AXP2101 rail-plan
backend; `lilygo-family-*`, `axp-power` and `i2c-adapter` are their host tests
(plan 394).
`python3 tools/check_m5gfx_pinning.py --env <env> --require-source` runs after
each firmware build and fails when a pin stops taking effect.

The StickS3 flash helper is fail-closed. Use `--preflight-only` to validate the
PMIC handshake without uploading. After a successful prepare, it must issue
`flash cancel` and confirm watchdog restoration before returning zero. The
historical `--dry-run` spelling has the same semantics. A missing,
unexecutable, or unsuccessful PlatformIO command after a successful preflight
must also trigger an automatic `flash cancel` attempt and report the restoration
result. Download recovery remains available after cancel by design, preserving
manual rescue for wedged devices. Never infer PMIC state from a missing port or
dependency.

## Dependency updates

Dependabot checks GitHub Actions, Python tooling, Android Gradle dependencies, and the Apple Swift package weekly. Routine minor and patch changes are grouped for review. Firmware pins in PlatformIO and ESP-IDF component manifests remain manual; Dependabot does not support those formats. Updates are proposed through pull requests and do not deploy or flash hardware. Pin Git-sourced PlatformIO dependencies to the full 40-character commit SHA so the VSCode extension can fetch them (upstream issue 309).
