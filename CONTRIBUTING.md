# Contributing

Contributions to the `furble` project are welcome. This fork tracks
[gkoh/furble](https://github.com/gkoh/furble) and offers its changes upstream.
`CLAUDE.md` and `AGENTS.md` carry the detailed engineering guide; this file is
the short contributor workflow.

## Use of LLMs

`furble` is carefully and purposefully crafted and will remain so for the
forseeable future.
All tools must be wielded responsibly and precisely, large language models are
no exception.

To ensure provenance and traceability, please ensure:
- you review all changes
- you understand the origin of the changes
- you take full responsibility for the changes
All contributions will continue to pass through human review before acceptance.

## Building

furble is an ESP-IDF 5.x project built with PlatformIO. It is not Arduino.

Install the pinned PlatformIO and serial-console tooling before using the
PMIC-safe uploader:

```sh
python3 -m pip install -r requirements.txt
```

The uploader also looks for `pyserial` in PlatformIO's virtual environment, so
it can be run with the system Python when PlatformIO was installed by `pio`
there. It never installs dependencies or contacts the device when the import
check fails.

Use `python3 tools/flash_prepare.py --port <device> --env <environment>` for a
PMIC-safe upload. Use `--preflight-only` to validate the handshake without
starting PlatformIO. The older `--dry-run` option remains an alias. Both forms
cancel a successful prepare and return zero only after confirming watchdog
restoration. Download recovery remains available after cancel by design. If
PlatformIO cannot be started or the upload exits unsuccessfully
after the watchdog is disabled, the helper also tries `flash cancel` and reports
whether restoration succeeded.

There are six release board environments: `m5stick-c`, `m5stick-c-plus`,
`m5stick-s3`, `m5stack-core`, `m5stack-core2`, and `waveshare-s3-eth`. Each has
a matching `-debug` environment that adds verbose logging and the USB serial
console. CI builds the six release environments and their mandatory debug
profiles. Pull requests build only the two mandatory Core debug profiles;
master pushes and manual runs build every debug environment, so the other
debug size and stack budgets are checked on master. Releases publish the six release images and five OTA-compatible debug
images. The Core single-factory USB debug profile remains developer-only.

CI also builds `m5stack-cores3` and `m5stack-cores3-debug`, the M5Stack CoreS3
port (not the SE). It is not a release, Pages or web installer image until a
unit has run it, so the six release images above are unchanged. See
`plans/393-cores3-port.md`.

Normal CI builds both Core debug profiles: the USB-only
`m5stack-core-usb-debug` and the dual-OTA `m5stack-core-debug`. Both fail
strictly, so a Core debug image that outgrows its OTA slot fails CI.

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

Firmware prereleases use a `v*` tag followed by a published GitHub prerelease.
The tag starts the Pages installer build; publishing the release starts the
firmware artifact workflow. The artifact publishing job alone requires scoped
`contents: write` permission. Verify its manifest, `sha256sum.txt`, and source
provenance before flashing hardware.

Every build needs the `FURBLE_VERSION` and `FURBLE_TEST` variables:

```sh
FURBLE_VERSION=dev FURBLE_TEST=0 pio run -e m5stick-s3
FURBLE_VERSION=dev FURBLE_TEST=0 pio run -e m5stick-s3-debug -t upload
FURBLE_VERSION=dev FURBLE_TEST=0 pio run -e waveshare-s3-eth
```

The plan 314 flash slimming brought `m5stack-core-debug` back inside its
dual-OTA slot. That env sets `-DLOG_LOCAL_LEVEL=ESP_LOG_VERBOSE` in
`build_src_flags`, and `pre:patches/furble_log_level.py` adds it to `lib/`, so
only furble's own code compiles DEBUG and VERBOSE logs there; build
`m5stack-core-usb-debug` for component debug output (plans/347). Set `M5GFX_BOARD` only on an env that runs on exactly one M5
board; `post:patches/m5gfx_board.py` applies it to the pinned M5GFX. The
Waveshare env pins `board_M5StampS3` instead, a board with no M5GFX arm, so the
patch returns it from the ESP32-S3 section before the first probe and no probe
touches its W5500 pins. Every env that sets `M5GFX_BOARD` needs the post
script, debug variants included. After a build,
`python3 tools/check_m5gfx_pinning.py --env <env> --require-source` checks
that the pin still names the board in the branch that env compiles.

Panel classes no board selects yet (plans/402: ST7796, RM67162, the 466x466
CO5300 and the UC8253 e-paper) compile only behind their `FURBLE_HAS_PANEL_`
macros. After changing one, compile all four on an ESP32-S3 env; the flag is set
by no environment, so the shipped images are unchanged:

```sh
PLATFORMIO_BUILD_FLAGS=-DFURBLE_COMPILE_PANEL_DRIVERS FURBLE_VERSION=dev FURBLE_TEST=0 pio run -e lilygo-tdeck
```

If the 4 MB Core debug image exceeds its dual-OTA slot, the developer-only
`m5stack-core-usb-debug` environment provides one large factory app partition:

```sh
FURBLE_VERSION=dev FURBLE_TEST=0 pio run -e m5stack-core-usb-debug -t upload
```

This is a USB-UART recovery profile, not a release or OTA-compatible image.
Keep the existing NVS partition by avoiding a full-chip erase. Returning to a
normal OTA image requires USB reflashing its dual-OTA partition table and
`ota_data_initial.bin`.

Validate its partition and upload contract without a build:

```sh
python3 tools/check_single_factory_profile.py
```

All board OTA application partitions begin at `0x20000`. The repository sets
this explicitly for PlatformIO uploads, including `-t nobuild -t upload`, so
an existing firmware artifact is not sent to PlatformIO's historical `0x10000`
default. If flashing an artifact manually, use the app offset from its
`flash_args` file, currently `0x20000`, and do not erase NVS unless a separate
migration requires it.

Development builds report `dev+g<unambiguous-hash>`. A tracked, staged, or
non-ignored untracked change appends `.dirty`; ignored-only changes do not.
Explicit release versions remain unchanged. See `CLAUDE.md` for the complete
build identity guidance.

A settings configuration change must be applied consistently across all six
committed release `sdkconfig.<env>` files, never for just one env. See
`CLAUDE.md` for the build traps.

The S3 and Core2 release sdkconfigs disable the boot-time PSRAM memory test.
Their debug environments merge `sdkconfig.spiram-memtest` back in, and the debug sdkconfig
script accepts comma-separated fragments for any custom diagnostic profile.
Every debug env merges `sdkconfig.debug` (end-of-stack watchpoint, heap
tracing) and `sdkconfig.stack-protector`, except the
`m5stack-core-debug` OTA profile, whose slot cannot hold the protector's
24 KB. The 8 and 16 MB envs add
`sdkconfig.coredump-flash`, which writes a core dump to the `coredump`
partition at the end of their tables. Read it back with
`esp-coredump info_corefile` against the matching `firmware.elf`.
`waveshare-s3-eth-debug` also merges `sdkconfig.full-diagnostics`. Its release
config carries the plan 106 group A values, and the fragment restores full
assertions, the VERBOSE log maximum and esp_err names for the debug image.

Board-specific ESP-IDF component dependencies need both a compiler define and
a CMake profile argument. CMake resolves components before conditional C++
compilation. See the Waveshare Ethernet environment for the established form.

## Pre-review checks

Run the fast scanner set before opening or updating a pull request:

```sh
python3 tools/pre_review.py --base origin/master
```

It runs the diff hygiene scanner, the settings contract scanner, clang-format
21 on the changed C and C++ files (`tools/check_format.py`), the C++ safety
scanner, the CI workflow checker, the simulator manifest checker, the datasheet
citation gate (`tools/check_datasheet_citations.py`), the coupling ratchet, and
the scanner unit tests. It fails closed on review-blocking findings. A missing
or non-21 clang-format fails the gate; install it with
`python3 -m pip install -r .github/workflows/clang-format-requirements.txt`.

The coupling ratchet, `tools/check_coupling_ratchet.py`, counts board identity
guards, `M5.` calls, `M5.getBoard()` switches and ESP-IDF or NimBLE types in
public headers, per file, against `tools/coupling_ratchet.json`. A count that
grows fails. Use a capability macro from `include/FurbleBoardCaps.h` or a
`Platform` function instead of a new board guard. A count that shrinks also
fails until you lock it in with
`python3 tools/check_coupling_ratchet.py --update` and commit the manifest.
pre_review runs it with `--base`, which also fails on any per-file growth over
the manifest committed at the base, so `--update` cannot hide growth. A board
guard counts each board macro on a `#if`, `#ifdef`, `#ifndef` or `#elif` line,
after joining backslash continuations, plus each `#define` that names one.
Capability macros must be `#define`d in `include/FurbleBoardCaps.h`; the scan
covers `sim/` and `tests/host/` as well.

The citation gate, `tools/check_doc_citations.py`, checks the `file:line` and
`file:start-end` citations in every non-ignored Markdown file. It fails a path
that names no file in this checkout, a line past the end of its file, and a
citation that names a symbol which is not on the cited line and not inside that
symbol's definition. The symbol half is deliberately narrow: it reads a symbol
only from the inline code span the citation annotates, so `legendSelectable()`
followed by `(src/FurbleUI.cpp:11512)` is checked, while a symbol mentioned
earlier in the sentence is not. Citations into a tree this checkout does not
contain (ESP-IDF, M5GFX, LVGL, esptool, newlib) are declared in
`tools/doc_citations.json` with a reason and counted as external, not verified.
A bare filename such as `Camera.h:203` is counted as unresolved and not
resolved, because the name may match a test stub or an upstream copy rather than
the file the author meant. An intentionally approximate citation goes in the
`allow` list of the same file with a reason; an entry that suppresses nothing
fails, so the list cannot rot into a blanket.

Be aware of what it cannot catch. A citation that names no symbol is checked for
its path and range only, so a wrong line inside the file passes. Drift that stays
inside one definition passes, and a definition's attached comment block counts as
part of it, so comment lines inserted directly above a cited definition pass too.
A symbol that appears on the cited line only in a comment or a log string
satisfies the on-line rule. A line that holds the named symbol and contradicts
the prose passes. `--base REV` checks only the citations that range could break
(every citation in a changed document, plus every citation anywhere that targets
a changed file, which is how a source edit that moves lines fails an untouched
plan), and it trusts every citation outside the range. pre_review runs the full
sweep, because the tree is clean and the sweep is one pass over the docs.

When a source edit moves cited lines, `tools/remap_doc_citations.py` moves the
citations through the diff, so no branch needs a throwaway script. It reads
`git diff -U0 FROM TO` for each cited file (TO defaults to the working tree) and
rewrites the line numbers in every Markdown file the gate scans. It also moves a
bare `:12` continuation that follows a full citation in the same paragraph or
table row; any other path in a code span ends that carry. A range maps its
endpoints. An endpoint inside an edited hunk maps to the hunk's new side, and a
deleted endpoint snaps to the nearest surviving line inside the range. It never
guesses. A deleted or edited cited line, a range with no surviving line, a
citation past the end of its file at `--from` and a citation into a renamed or
deleted file are printed and left alone, and the exit status is 1. A citation on the gate's allow list is left alone. `--check` is the
dry run and fails when a citation would change.

A citation on a Markdown line unchanged since `--from` is moved. A line that
differs from its `--from` side only in citation numbers is checked per
citation: the old number is moved, the mapped number is already in place, and
anything else fails the run. That makes a second run a no-op, and it makes a
second run after more source edits fail loudly instead of skipping the lines
the first run moved. Remap once per base, or commit and pass the new commit as
`--from`. A line added or reworded since `--from` is taken to be written
against the new code, left alone, and listed when the map would move it. On a
branch, after editing sources:

```sh
python3 tools/remap_doc_citations.py --from "$(git merge-base HEAD origin/master)"
python3 tools/check_doc_citations.py
```

After a rebase, resolve a conflicting citation line to the new base's side.
Run the tool for the lines that came from the new base first, then for the
lines the branch carried (`ORIG_HEAD` is the old branch tip the rebase leaves
behind). The second run sees the first run's numbers as already in place. The
order matters: the other order can fail on a line the new base remapped.

```sh
python3 tools/remap_doc_citations.py --from "$(git merge-base HEAD origin/master)" --to HEAD
python3 tools/remap_doc_citations.py --from ORIG_HEAD --to HEAD
python3 tools/check_doc_citations.py
```

Taking the new base's side drops any branch prose on a conflicting line.
Re-apply that prose by hand after the runs; the tool rewrites numbers only. The
citation gate still runs last, because a line map cannot see a citation that was
already wrong.

To run it on every push, enable the tracked hook once per clone:

```sh
git config core.hooksPath .githooks
```

`.githooks/pre-push` reviews each pushed commit against `origin/master` and
skips branch deletions; `git push --no-verify` bypasses it for one push.
Claude Code sessions in this repository load the tracked
`.claude/settings.json`, whose `env` sets the same `core.hooksPath` through
`GIT_CONFIG_COUNT`, so every agent push runs the hook without a per-clone
setting. Setting `core.hooksPath` replaces `.git/hooks`; furble stores no Git
LFS objects, so the LFS hooks a global `git lfs install` places there are not
needed.
If you already export `GIT_CONFIG_COUNT` for other settings, add
`core.hooksPath` to your own list; the project env replaces it in Claude Code
sessions.

Run the sanitized host tests when touching C++ state, containers, camera
drivers, or simulator fixtures. They cover every host test except the two
ThreadSanitizer probes, which the normal host build runs through
`tests/host/run_tsan_race.sh`. Pass `-R <regex>` to run a subset:

```sh
sh tools/run_sanitized_host_tests.sh --clean
```

Review threads are a merge gate, not a suggestion. Before merging any pull
request, every review finding must be fixed in the branch, or proven false or
outdated with evidence in the thread and in the remediation plan. Run the
online check against the pull request:

```sh
python3 tools/check_review_threads.py --repo owner/name --pr <number>
```

It queries the GitHub GraphQL API through `gh api graphql` and fails closed on
API errors, so a missing token or network is never treated as a clean result.
`--allow-no-checks` reads the workflow path filters with PyYAML, pinned in
`.github/workflows/ci-checker-requirements.txt`
(`python3 -m pip install -r .github/workflows/ci-checker-requirements.txt`);
without it the override fails closed.
The filters come from the pull request's base commit, named by `baseRefOid` in
the pull request payload and read through
`gh api repos/{owner}/{name}/contents/.github/workflows?ref=<oid>`. They never
come from your checkout, because a clone can be stale against the base. A pull
request that edits `.github/workflows/` never qualifies for the override: GitHub
evaluates the pull request's own copy of a workflow for its pull_request run, so
the edit changes what CI runs and the base filters cannot see a broadened
filter. The gate fails closed,
with exit 2, when the base oid is missing, when the API errors, and when a
workflow at that commit cannot be fetched or parsed, so a broken base is never
a pass. The checkout-reading local mode is a test-only fallback: `--pr` is
mandatory, so the gate never reaches it. The defect and its evidence are in
[plans/implemented/331-merge-gate-base.md](plans/implemented/331-merge-gate-base.md).
It also fails when the pull request head has no check runs at all, or any
check is still running or did not pass. Actions was once disabled on the
fork for three weeks, and pull requests merged with no CI; a head without
checks is now a hard failure. A pull request whose paths no workflow covers
(web-installer only, say) passes that rule only with
`--allow-no-checks "<reason>"`, and the gate prints the reason.
Do not wire this into offline pre-review or fork CI jobs. The remediation pull
request itself must pass the same check before it merges. Record the audit in
its `plans/NN-review-feedback.md` table.

`pre-review.yml` runs the scanners on every pull request; `host-sanitized.yml`
runs the sanitized host tests when C++ paths change. The fuzz targets fail to
configure without ASan/UBSan unless you pass `-DFURBLE_FUZZ_ALLOW_UNSANITIZED=ON`,
and `tools/check_fuzz.py` rejects a host build configured that way. The `sim-sanitizers` job in
`sim-e2e.yml` runs the certified e2e suite under ASan, UBSan and LeakSanitizer
on Linux. LeakSanitizer does not run on macOS, so reproduce a leak report in a
Linux container with `FURBLE_SIM_SANITIZE=address,undefined`, the job's
`ASAN_OPTIONS`, and `sim/lsan.supp` and `sim/ubsan.supp`. Those files list only
third-party sites, each with its reason. A sanitized macOS build links an
rpath to SDL3, because Homebrew's sdl2-compat cannot find SDL3 under the ASan
dlopen interceptor and shows a dialog instead; confirm it with `otool -l`
first. The sim-e2e S3 job also runs `sim/scripts/run-env-order.sh`, which
fails any environment growth while SDL is live. The scanners cover absolute
workstation paths, whitespace and generated artifacts, debug leftovers,
behavior/doc/test coupling, settings defaults and board branches, wire-ID
ledger drift, container bounds, unsafe filesystem removal, low-byte sentinel
assertions, and terminal-state lock acquisition.

Run the static analyzers when touching C/C++:

```sh
cmake -S tests/host -B .pio/static-build -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
cmake -S sim -B .pio/static-sim   -DCMAKE_EXPORT_COMPILE_COMMANDS=ON   -DFURBLE_DEP_ROOT="$PWD/.pio/libdeps/m5stick-s3"   -DFURBLE_LVGL_DIR="$PWD/managed_components/lvgl__lvgl"
for env in m5stick-s3 m5stick-c; do
  FURBLE_VERSION=dev FURBLE_TEST=0 pio run -e $env -t compiledb
  python3 tools/firmware_compile_db.py --env $env
done
python3 tools/check_static_analysis.py --base origin/master   --build-dir .pio/static-build --build-dir .pio/static-sim   --build-dir .pio/static-build/firmware-m5stick-s3   --build-dir .pio/static-build/firmware-m5stick-c
```

The gate runs cppcheck and clang-tidy on changed files under `src/`,
`lib/furble/`, `lib/hal/`, `include/`, and `sim/`. `.clang-tidy` records the check set;
`tools/check_static_analysis.py` records the cppcheck suppressions and their
reasons. `static-analysis.yml` runs the same command on pull requests that
touch C/C++ paths.

The firmware databases cover the ESP-IDF-only sources, such as the WiFi,
Ethernet, IR and IMU drivers, that the host and simulator builds never
compile. `tools/firmware_compile_db.py` rewrites the Xtensa GCC commands for
clang: an i686 stand-in target, `__XTENSA__` defined, GCC-only flags dropped,
the toolchain's libstdc++ and newlib as system headers, `-nostdlibinc` so
clang never falls through to the host's `/usr/include`, and `-w` because GCC
owns firmware compiler warnings. A changed source that no database compiles
fails the gate; the only exemptions are listed in `NO_COMPILE_DB` with their
reasons. The gate passes clang-tidy a header filter anchored to the checkout,
because `.clang-tidy`'s `HeaderFilterRegex` also matched `src/` inside
vendored paths such as `.pio/libdeps/<env>/M5GFX/src/` and
`sim/.pio/libdeps/sim/`. The anchored filter still accepts the `..` steps
CMake keeps in include paths, such as `tests/host/../../include/`.

`cppcoreguidelines-owning-memory` flags C++ `new` and `delete` outside a
`std::unique_ptr`. FILE handles and the C allocators are left to the
path-sensitive `clang-analyzer-unix.Stream` and `unix.Malloc` checks. The
memory families are `WarningsAsErrors`; a promoted check in a vendored header
is not a compile failure, but any other clang-tidy error is.

### Sim-first release gates

Hardware flashing is gated on the simulator. Run the coverage manifest, the
hardware-quirk gate, the memory-profile dump, the full input/API/memory fuzz
corpus, the full configuration permutations and the readiness report:

```sh
python3 tools/check_sim_scenarios.py
python3 tools/check_sim_coverage.py --require-ready
sh sim/scripts/check-doc-tokens.sh
sh sim/scripts/check-hardware-quirks.sh
sh sim/scripts/run-panic-fixtures.sh
python3 sim/scripts/run-memory-profile.py
python3 sim/scripts/run-fuzz-target.py --all
python3 sim/scripts/run-permutations.py --compact
python3 tools/check_flash_readiness.py --ready
```

`run-memory-profile.py` seeds each board from `sim/coverage/board_heap.json`.
After a change that moves static RAM or a boot allocation, rebuild the six
release envs and run `python3 tools/derive_sim_heap.py`; see
`docs/sim-memory-profiler.md`.

After a firmware build, `python3 tools/stack_budget.py --env <env>` checks
each task's worst-case stack from the `-fcallgraph-info=su` call graph against
`tools/stack_budget.json`. Firmware CI runs it after every build. Add a task
there when you create one. A recursion or an `alloca`/VLA frame on a task's
path fails the check until `recursion_bounds` or `dynamic_bounds` in the
manifest cites a bound from source. A path that ends in `abort` or an assert
also pays the ESP-IDF panic handler, which runs on the same stack. Cut a call
edge with `infeasible_calls` only when you can cite the guard that makes it
unreachable by file and line. A `-debug` env is checked against the task's
`debug_stack_bytes` and `sdkconfig.debug`; a task that needs more in debug
images gets a named `..._DEBUG_EXTRA` under `FURBLE_DEBUG_BUILD` in the file
that owns its stack. See `docs/stack-budget.md` for the indirect
call rules, the bounds, the panic rule and the limits.

`python3 tools/check_size_budget.py --env <env>` then checks that
`firmware.bin` fits its app partition and that static DRAM
(`.dram0.data + .noinit + .dram0.bss`) and IRAM stay inside
`tools/size_budget.json`. Each RAM budget is the measured size plus at least
512 bytes of headroom, rounded up to a KiB, so real growth fails while a few
bytes of churn do not. Raise it with `--write` and give the reason in the PR.
Firmware CI runs it after the stack budget; the reproducible workflow runs it
on `esp32-s3-headless`, which the firmware matrix does not build.

`run-panic-fixtures.sh` needs the default binary and the `FURBLE_SIM_MQTT=1`
binary. Every sdkconfig aborts on a failed allocation, so the simulator does
too: each fixture must exit 3 with `SIM PANIC` and leave a panic record for the
next boot. A scenario cannot pass by surviving an allocation failure.

`tools/check_flash_readiness.py` validates per-target fuzz results, unique and
complete permutation results in manifest order, and the exact memory-profile
scenario set. A top-level `status: pass` alone is not evidence. Coverage
entries must name executable scenario `assert` lines; a matching token in a
comment or log string does not count.

## Testing

Validation workflows use path filters and run for pull requests stacked on any
base branch. To validate a branch manually, open the Actions tab, select the
workflow, choose **Run workflow**, and select the branch. Android dispatches
run unit tests and an APK build by default; enable `run_emulator` when the
slower emulator smoke test is needed. CI checks this trigger policy with
`python3 tools/check_ci_workflows.py`.
Every pull request workflow groups its runs on the workflow, the ref and a run
key that only `pull_request` collapses to `shared`, with `cancel-in-progress`
set to `${{ github.event_name == 'pull_request' }}`. A newer head stops the run
it supersedes. Push, release tag, schedule and dispatch runs key the group on
`github.run_id`, so each keeps a private slot: GitHub replaces a pending run in
the same group whatever `cancel-in-progress` says, so a shared group would cancel
master pushes. The ref of a stacked pull request is its own merge ref, so a stack
and its base never cancel each other. Re-run the newest run of a workflow only: a
re-run re-enters its group, and re-running an older run on a pull request can
cancel the current head. The evidence is in
[plans/implemented/392-ci-concurrency.md](plans/implemented/392-ci-concurrency.md), and
`tools/check_ci_workflows.py` asserts the exact expressions.
Node.js is also required for the installer event-flow regression in
`tests/test_check_ci_workflows.py`; the standard GitHub-hosted Ubuntu runner
provides it.
All simulator scenarios are catalogued in
`sim/scenarios/manifest.json`. Check ownership and certification metadata with
`python3 tools/check_sim_scenarios.py` after changing those scenarios, and
`sh sim/scripts/check-doc-tokens.sh` after changing scenario seeds. The
`sim-e2e` workflow runs both checks.
CI obtains each suite's certified paths from that manifest; do not introduce a
directory glob or hand-maintained suite list as an alternate source of truth.
The power-gate comparator applies its `--threshold` on both increases and
decreases. The default 10% value is compatibility policy, not calibrated
hardware noise. It also guards activity: timer fires and invalidated or flushed
pixels fail beyond `--activity-threshold` (default 25%, plus 2 fires or 1,024
pixels of absolute slack). A scenario may opt out of named metrics, with a
reason, in `tools/power-model/activity-optout.json`. Run
`python3 -m unittest tests/test_power_compare.py` for its focused regression
coverage.
Manual PlatformIO dispatches run the complete firmware matrix. They do not
attempt to infer changed paths without a pull request or push comparison base.

- Host tests compile the production camera code with plain clang or g++, no
  radio or ESP-IDF needed:

  ```sh
  cmake -S tests/host -B /tmp/furble-host-build
  cmake --build /tmp/furble-host-build
  ctest --test-dir /tmp/furble-host-build --output-on-failure
  ```

- The `tests/host/run_tsan_race.sh` gate fails on any ThreadSanitizer warning
  or non-zero child status and requires the exact completion line
  `control-connect-camera-race: PASS`. Check this shell contract without a
  compiler with `sh tests/host/run_tsan_race_contract.sh`.

- The web installer's browser code is tested under Node. The Python tooling
  suite runs it, so `python3 -m unittest discover -s tests -p 'test_*.py'`
  covers it and skips it when Node is not installed. Run it alone with
  `node tests/web-installer/provision.test.cjs`. The provisioning encoder and
  the firmware codec are both pinned to
  `tests/web-installer/provision-fixture.json`.

- Run the fuzz gate before building a hardware image:

  ```sh
  python3 tools/check_fuzz.py --full \
    --host-build /tmp/furble-fuzz-host \
    --mqtt-binary sim/build-mqtt/furble-sim
  ```

  `--smoke` is the pull-request budget. The fixed seeds are in
  `tests/fuzz/seeds.json`; `tests/fuzz/README.md` lists the replay commands.
  The gate covers seeded input on all three panels in both layouts, the WebUI,
  companion, MQTT and OTA protocol fuzzers, the fixed memory-pressure
  scenarios and randomized heap-pressure boots. The committed artifact in
  `sim/coverage/fuzz_results.json` passes: 11 targets, 145 seed runs, 124,148
  iterations and zero failures. The
  earlier MQTT owner stack overflow and Home Assistant discovery OOM are fixed
  and carry regressions; no fuzz seed is open.

- Before a hardware flash, run the simulator evidence gate:

  ```sh
  python3 tools/check_sim_scenarios.py
  python3 tools/check_sim_coverage.py --require-ready
  sh sim/scripts/check-doc-tokens.sh
  sh sim/scripts/run-boundary-conformance.sh
  sh sim/scripts/check-hardware-quirks.sh
  sh sim/scripts/run-panic-fixtures.sh
  python3 sim/scripts/run-memory-profile.py
  python3 sim/scripts/run-permutations.py --compact
  python3 sim/scripts/run-fuzz-target.py --all
  python3 tools/check_flash_readiness.py --ready
  ```

  `check_flash_readiness.py --ready` is the only authority for a flash
  candidate. It refuses approximate or unmodeled hardware entries, pending
  fuzz results, unfixed failing seeds, incomplete or failed permutations,
  memory-budget misses, missing memory profile dumps and a dirty worktree, so
  commit or stash before the final run. The full permutation run is not a
  pull-request smoke test; a `--limit` run is smoke evidence only. See
  [docs/sim-coverage.md](docs/sim-coverage.md) and
  [docs/sim-memory-profiler.md](docs/sim-memory-profiler.md).

- The protocol and camera vector tests live under `tests/protocol` and
  `tests/camera`. CI runs them through `protocol-tests.yml` and
  `camera-tests.yml`.
- The host SDL simulator under `sim/` runs the real UI on a desktop. Build it
  with `sim/build.sh`. It drives scripted UI runs, the seeded UI fuzzer, and the
  documentation screenshot capture. Incremental builds use compiler depfiles;
  the cache stamp also identifies the absolute firmware, dependency, and LVGL
  roots so shared build directories cannot mix checkout objects. Verify the
  cache with `sh sim/scripts/test-build-deps.sh` after changing the build
  script. It never changes firmware behavior. On macOS the build links SDL3
  directly next to Homebrew's sdl2-compat, so a broken SDL3 install fails the
  launch on stderr instead of opening a blocking dialog.
- UI screenshot CI uses `FURBLE_SIM_NO_TOUCH=1` for the StickS3 and asserts
  each page before capture. Its setup routes are not physical-input validation.
- UI fuzz CI runs all three panel binaries in touch and physical-button
  (`FURBLE_SIM_NO_TOUCH=1`) modes. Use the same `run-fuzz.sh` defaults in both;
  a passing touch run does not validate physical input-device lifetimes.
- After building the simulator, run `FURBLE_SIM_BIN=sim/build/furble-sim sh
  sim/scripts/check-preferences-lifecycle.sh` to check explicit and generated
  preference ownership; `sim-e2e.yml` runs the same gate in CI.
- The USB serial console in debug builds is the automation surface for settings,
  GPS, shutter, and status. See `docs/console-commands.md`.
- Hardware verification happens before a PR. Only Fujifilm cameras are available
  for hardware tests. Other vendors are covered by code review and the FauxNY
  test camera, and are declared untested in the PR.
- Coverage of the firmware sources is measured across both stacks with
  `python3 tools/coverage.py`, and CI holds it to the per-stack, union and
  per-file minimums in `tests/coverage_floor.json`. A change that raises
  coverage should raise the floor in the same commit with
  `python3 tools/coverage.py --ratchet`. See `docs/coverage.md`. On Ubuntu,
  install `libclang-rt-18-dev` next to `clang-18`; it holds the profile
  runtime and is only a recommended dependency.
- The Apple workflow runs unsigned iOS simulator and macOS tests. After the
  macOS tests pass, it uploads `furble-companion-macos-debug-unsigned`, which
  contains the unsigned Debug app, a SHA-256 checksum, and source/Xcode
  provenance. This is a testing artifact, not a signed release or installer.
- Release tags beginning with `companion-test-` are reserved for companion
  testing and are excluded from the firmware release workflow. Other release
  tags retain the existing firmware build and publication path.

## Style

- Short declarative sentences. Plain English. No em-dashes anywhere: code
  comments, commits, PRs, and docs.
- 2-space indent. Match existing naming. clang-format 21 is enforced in CI; see
  `.clang-format`.

## Camera protocol changes

A new camera vendor or model needs its protocol data source cited in the PR:
a BLE HCI snoop log, a public protocol document, or an existing reference
implementation. State the hardware validation status explicitly.

## Plans

Each change is tracked by a numbered document under `plans/`. Update the
matching `plans/NN` doc in the same PR with the implementation state and any
deviation from the plan and its reason.

## Documentation

Docs must stay in sync with the code. Any PR that changes user-facing behavior,
settings, console commands, supported hardware, cameras, vendors, GPS units,
boards, or the UI must update the matching docs in the same PR. The doc surface
to change-type mapping is the "Documentation" section of `CLAUDE.md`. The wiki
is in-repo under `docs/wiki/`.

## Pull request checklist

A PR must have zero unresolved review threads before merge. Record every
Copilot or human finding as fixed, already fixed, or a false positive with
evidence. Resolving a thread without a fix is not acceptable. This rule also
applies to a remediation PR that closes review findings. The final gate is
`python3 tools/check_review_threads.py --repo owner/name --pr <number>`, after
`python3 tools/pre_review.py --base origin/master` and
`sh sim/scripts/check-doc-tokens.sh` pass.

- [ ] Every review thread is resolved with a fix or recorded evidence, not just marked resolved.
- [ ] Builds clean for the affected board envs (`FURBLE_VERSION=dev FURBLE_TEST=0 pio run -e <env>`).
- [ ] Host tests pass (`ctest --test-dir /tmp/furble-host-build`) where they apply.
- [ ] clang-format 21 clean. No em-dashes. Plain English.
- [ ] Static analysis clean for changed C/C++ files.
- [ ] The matching `plans/NN` doc is updated with implementation state and deviations.
- [ ] Docs updated for this change (README / docs / wiki / walkthrough+screenshots as applicable).
- [ ] New camera or vendor work cites its protocol data source and states the hardware validation status.
- [ ] Hardware verified, or the untested surface is declared in the PR.

Reviewers confirm the mapped docs were updated for any user-facing, behavior, or
UI change before approving.

## Dependency updates

Dependabot checks GitHub Actions, Python tooling, Android Gradle dependencies, and the Apple Swift package weekly. Routine minor and patch changes are grouped for review. Firmware pins in PlatformIO and ESP-IDF component manifests remain manual; Dependabot does not support those formats. Updates are proposed through pull requests and do not deploy or flash hardware.

Pin Git-sourced PlatformIO dependencies to the full 40-character commit SHA. The VSCode PlatformIO extension fetches the pin as a remote ref, so a short SHA fails with `couldn't find remote ref` (upstream issue 309).
