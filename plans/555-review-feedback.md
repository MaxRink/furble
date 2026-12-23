# PR 555 review feedback: StickC-family simulator alignment

Reviewed at `f6f589d2` (`fix/stickc-sim-align`) against `origin/master`
`feeb02fa`, merge base `d31b8f95`, in a throwaway worktree under
`/tmp/furble-555-review/wt`. Review posted as
https://github.com/MaxRink/furble/pull/555#pullrequestreview-6090705397.
GitHub refuses a formal `REQUEST_CHANGES` from the author account, so the
review is a comment review carrying the same verdict. Nothing pushed.

The counts and the five local gates reproduce. The reconstruction is not
mergeable as written: one static-analysis gate is red, one key that the plan
calls modeled is a constant, one board fact the plan calls modeled is not read
by any code, and three statements about the tree are contradicted by the tree.

## Blocker: `hw.led_active_low` is handled twice

`sim/hardware_model.cpp:3249` is the new row read; `sim/hardware_model.cpp:3281`
is the pre-merge `cap` copy and can never run. The CI job says so:

```text
cppcheck and clang-tidy (run 46020695181, job 140579279732)
cppcheck sim/hardware_model.cpp:3281: warning: Identical condition
'sub=="led_active_low"', second condition is always false
[identicalConditionAfterEarlyExit]
FAIL: 1 static-analysis finding(s)
```

Delete `:3114-3116` and the `board_caps_t` columns it reads
(`sim/hardware_model.cpp:115-116`), or point `hw.ir_mark_low` (`:3285`) at the
row and keep one copy. As it stands the two halves of one fact are sourced
differently, which is the duplication the plan removes for `audio`,
`rtcBatteryBacked` and `timedWake` and leaves in place here.

## Blocker: `hw.ir_mark_level` is a constant that three scenarios claim to pin

`sim/hardware_model.cpp:3238-3243` returns `"high"` without reading any row.
The rows disagree: `src/FurbleBoard.cpp:148` and `:152` set `irMarkLow = true`
for the StickC and Plus, `:156` sets false for the Plus2.

Asserted at `hw-stickc-capabilities.txt:47`, `hw-stickc-plus2-capabilities.txt:31`
and `hw-plus2-shared-led-ir.txt:27`; `hw-plus2-shared-led-ir.txt:18-19` claims
"swap the mark level and ir_mark_level fails"; `docs/sim.md:1369` lists it under
"board-row facts"; `plans/351-stickc-sim-align.md:129` calls it modeled.

Probe on the branch build, two rows, one answer:

```text
# seed hw_profile sticks3 (irMarkLow false) and seed hw_profile stickc (irMarkLow true)
assert ok: hw.ir_mark_low = no      # sticks3
assert ok: platform.rail = on
ASSERT FAILED: hw.ir_mark_level expected 'low' got 'high'
```

The key cannot fail, which is the defect class the plan opens with. Either read
`irMarkLow` and decide what the key means (encoder level versus lit pin level,
which differ by the inversion the row carries), or drop the key and the three
asserts and keep `hw.ir_mark_low`.

## Blocker: the rail boot level is not modeled

`hwRailBootOn()` (`sim/hardware_model.cpp:1861-1864`, declared
`sim/hardware_model.h:341`) has no caller. `platform.rail`
(`sim/driver.cpp:2554-2557`) reports `furble_sim_uart_rail_on()`, the fake
receiver's own `bool railOn = true;` (`sim/fake_uart.cpp:162`), on every profile.

Probe: `seed hw_profile sticks3`, then `assert hw.rail_boot off` passes and
`assert platform.rail on` also passes. Consequences:

- `hw-stickc-gps-rail-boot.txt:28-29` asserts a value nothing derives from the
  row, and the teeth at `:12-14` ("seed the rail off ... and rail_boot /
  platform.rail fail") cannot be exercised: no seed turns the receiver rail off.
- `plans/351-stickc-sim-align.md:132` ("the board row decides whether the
  firmware sees it on") is false.
- `plans/351-stickc-sim-align.md:47` and `hw-stickc-gps-rail-boot.txt:9-10` say
  `hw-psram-octal-sticks3.txt` pins the rail off; that scenario has no rail
  line.
- `sim/coverage/hardware_quirks.json:3239-3250` marks the quirk "modeled" with
  `platform.rail` as its assertion.

Either seed the receiver rail from `hwRailBootOn()` at `hwStart()` (and let the
StickS3 scenario assert `off`), or restate the scenario and the plan as "the
fake receiver is powered at boot on every profile; the row's level is reported
by `hw.rail_boot` only".

## Blocker: plan 351 describes a tree that is not this one

- `plans/351-stickc-sim-align.md:55` and `:149-157` say the Plus2 row is
  `rtcBatteryBacked = false` and that both Plus2 scenarios assert `no`. The row
  is `true` (`src/FurbleBoard.cpp:156`) and both scenarios assert `yes`
  (`hw-stickc-plus2-capabilities.txt:51`, `hw-pmic-plus2-no-pmic.txt:47`). The
  deviation bullet argues against the pass-1 instruction on a row that does not
  exist. The inline comment at `hw-stickc-plus2-capabilities.txt:47-49` still
  says "not battery backed", two lines above `assert hw.rtc_backed yes`.
- `plans/351-stickc-sim-align.md:49` and `sim/hardware_model.cpp:207-211` say
  every committed sdkconfig is DIO including the S3. It is not:
  `sdkconfig.m5stick-s3:558` is `CONFIG_ESPTOOLPY_FLASHMODE_QIO=y`, as are
  `sdkconfig.esp32-s3-headless`, `sdkconfig.waveshare-s3-eth`,
  `sdkconfig.lilygo-tdeck` and `sdkconfig.lilygo-twatch-ultra`, while
  `STICKS3_EXTRA` (`sim/hardware_model.cpp:1010-1011`) and four sibling rows
  record `dio`.
- `hw-stickc-plus-capabilities.txt:32` still says "still no self-wake path"
  above `assert hw.timed_wake rtc-alarm`, the same pre-#505 residue.

## Blocker: the Tough's audio premise is false

`plans/351-stickc-sim-align.md:58`, `:162` and `:185`, and
`hw-profile-tough.txt:12`, justify keeping `hw.audio yes` with "M5Unified gives
the board no internal speaker". The pinned M5Unified does give it one:

```text
M5Unified 0.2.20, pinned copy under .pio/libdeps, src/M5Unified.cpp speaker setup
      case board_t::board_M5Tough:
        // The magnification is set higher than Core2 here because the waterproof case reduces the sound.
        spk_cfg.magnification = 24;
        NON_BREAK;
      case board_t::board_M5StackCore2:
        if (cfg.internal_spk) { ... pin_bck 12, pin_ws 0, pin_data_out 2 ... }
```

and `tests/host/board_profile_test.cpp:339` already says
`check(tough.feedbackSound, "Tough has the NS4168 1 W speaker")`.

Keeping `yes` is correct. The scenario comment and the "Still needs hardware"
entry are not: they invent an open question that two sources in the tree answer.

## Blocker: the firmware coverage claim in the PR body is wrong

"`src/FurblePlatform.cpp` ... is compiled by both simulator builds" holds for
the header only. `sim/build.sh:380-452` lists `src/*.cpp` one by one and omits
`src/FurblePlatform.cpp`; the simulator compiles `sim/FurblePlatformSim.cpp`
instead. The edited file is compiled by the firmware envs (CI green) and by four
host targets (`tests/host/CMakeLists.txt:3283`, `:3331`, `:3363`), of which
`boundary_platform_timed_wake_test` (`:3359`) drives the PM1 branch under
`FURBLE_M5STICKS3`. No host test reaches the BM8563 branch: `setAlarmIRQ`
appears only in shims.

The checklist line should say that, and should name the follow-up that closes
it, or the BM8563 branch of `Platform::powerOffUntil()` ships with a compile
check and no behaviour check on the production path.

## Fix in the same pass

- `plans/README.md:189` is a blank line inserted inside the plan table.
- `verifyPlus2Timer()` (`sim/scenarios/e2e/hw-plus2-rtc-wake.txt:7`,
  `sim/FurblePlatformSim.cpp:386`) does not exist; the function is
  `verifyBm8563Timer()` (`src/FurblePlatform.cpp:104`).
- Dead API: `hwRailBootOn()` (`hardware_model.cpp:1861`), `hwIrBusy()` (`:1851`),
  `hwRtcTimedAlarmBoard()` (`:2187`), declared at `hardware_model.h:335`, `:339`,
  `:244` with no callers. `hwAction` duplicates `ir-frame` and `feedback-light`
  (`hardware_model.cpp:2732-2743`) against the driver branches
  (`sim/driver.cpp:1544-1558`); the `hwAction` copies are unreachable because
  the SIMPLE chain answers first (`driver.cpp:1616` is the fallback).
- `hwRtcEnabled()` (`hardware_model.cpp:1741-1745`) documents itself as
  `M5.Rtc.isEnabled()`, which is the row's `rtcOnBus`, while it returns
  `caps.rtc` (chip fitted). They differ on `board-row-twatch-ultra.txt:25-27`
  today without consequence, but the comment should say which question the
  function answers.

## Note for the plan

For every column the model now reads, the `board-row-*` twin asserts are
self-checks: `hw.audio` at `board-row-stickc.txt:30-31` is the same read as
`board.audio`, and so are rtc_backed, timed_wake, motion wake and
led_active_low. The plan admits this for the Tough only; say it once for the
whole set, and keep the twin only where the two sides are genuinely different
sources (`board.rtc_on_bus` versus `hw.rtc`, the caps rows, the flash part
versus the image).

## Verified correct, do not churn

- The motion-scale drop is safe. `include/FurbleIMUMotionScale.h` is master's
  (`0c585de9`, plan 332, 174 lines); consumers are
  `src/FurbleIMUMotionBMI270.cpp:10`, `src/FurbleIMUMotionMPU6886.cpp:10`,
  `src/FurbleIMU.cpp:15`, `sim/imu_motion_model.h:8` and two host tests. This PR
  touches none of the five files it lists.
- The RTC calendar drop is safe. #507 (`c644f39e`) owns the chip, the sidecar,
  the `TimeKeeper` seam and the `hw.rtc_*` keys. The `hardware_model.h` diff is
  additions only and the new `rtc.*` namespace does not collide with anything.
- The `ir-frame` and `feedback-light` wiring is real. Removing both handler
  sites makes `action ir-frame` return `INVALID, expected APPLIED` (exit 2);
  restored, the probe is exit 0.
- The six scenarios are the whole manifest delta: 66 to 72 on `m5stick-c`, 277
  unchanged on `m5stick-s3`.

## Gates re-run at f6f589d2

```text
python3 tools/check_sim_scenarios.py            sim scenario manifest is complete
sh sim/scripts/check-doc-tokens.sh              sim documentation tokens are present
python3 tools/check_sim_coverage.py             228/228, 23/23, 11/11, 6912/6912
python3 tools/check_doc_citations.py --root .   0 errors, 3785 citations, 206 files
python3 tools/pre_review.py --base origin/master PASS, 14 gates
sh sim/scripts/run-e2e.sh (m5stick-s3)          All 277 end-to-end scenarios passed.
FURBLE_SIM_BOARD_ID=m5stick-c run-e2e.sh        All 72 end-to-end scenarios passed.
```

The static-analysis job is the one gate that fails, and it fails on the
reconstruction itself.

## Resolution

Re-checked against the merged tree, master `8feaf591`, which contains the #555
merge `8da99ca5`. Every blocker and every "fix in the same pass" item is fixed
in code or text; none is a false positive. The line numbers are at this rebased
branch: master `59247a76` plus the documentation edits below.

| Finding | Status | Evidence |
| --- | --- | --- |
| `hw.led_active_low` handled twice | Fixed | One read at `sim/hardware_model.cpp:3263`, from the row. The `cap` copy and its `board_caps_t` columns are gone. `sim/driver.cpp:2400` is the separate `board.led_active_low` twin key, not a second `hw.` handler. |
| `hw.ir_mark_level` is a constant | Fixed | `sim/hardware_model.cpp:3252-3258` returns `low` or `high` from the row's `irMarkLow`. Plan 351 records the flip probe that makes it fail (`plans/351-stickc-sim-align.md`, Review round 1). |
| Rail boot level not modeled | Fixed | `railBootOnFor()` (`sim/hardware_model.cpp:1178`) seeds `hw.rail.on` at start and at reset (`:1812`, `:2490`), and `platform.rail` reads `hwRailOn()` (`sim/driver.cpp:2649`), not the fake receiver's flag. |
| Plan 351 describes another tree | Fixed | The Plus2 row is stated as `rtcBatteryBacked = true` (`plans/351-stickc-sim-align.md:57`), the flash mode row names the QIO auto-detect sdkconfigs (`sim/hardware_model.cpp:204-208`, `plans/351-stickc-sim-align.md:51`), and the "not battery backed" and "still no self-wake path" comments are gone (`sim/scenarios/e2e/hw-stickc-plus2-capabilities.txt:47-52`, `sim/scenarios/e2e/hw-stickc-plus-capabilities.txt:32-34`). |
| The Tough's audio premise is false | Fixed | `sim/scenarios/e2e/hw-profile-tough.txt:11-16` cites the M5Unified `board_M5Tough` speaker setup and the host test, and keeps `hw.audio yes`. |
| Firmware coverage claim in the PR body | Fixed | The merged PR body says `sim/build.sh` does not compile `src/FurblePlatform.cpp`, names the three host targets that do, and names the BM8563 branch follow-up (a host double for `setAlarmIRQ`, or a bench timed wake on the Plus2). |
| Blank line inside the plan table | Fixed | No blank line remains inside the `plans/README.md` table. |
| `verifyPlus2Timer()` does not exist | Fixed | Both sites now name `verifyBm8563Timer()` (`sim/FurblePlatformSim.cpp:386`, `sim/scenarios/e2e/hw-plus2-rtc-wake.txt:7`), defined at `src/FurblePlatform.cpp:308`. |
| Dead `hwRailBootOn`, `hwIrBusy`, `hwRtcTimedAlarmBoard` and the `hwAction` duplicates | Fixed | None of the three names appears under `sim/`, and `ir-frame` and `feedback-light` are handled once, in `sim/driver.cpp:1551` and `:1559`. |
| `hwRtcEnabled()` comment | Fixed | `sim/hardware_model.cpp:1854-1862` says it answers the caps row, not `M5.Rtc.isEnabled()`. |
| Note for the plan: twin asserts are self-checks | Fixed | `plans/351-stickc-sim-align.md`, "What the twin asserts are worth", states it once for the whole set and names the twins that compare different sources. |

The record was left untracked when #555 merged. It is committed by the
#531-#555 retrospective follow-up, which also updates the plan 351 status line
to the merge.
