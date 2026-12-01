# 564 - Review feedback for the Core debug headroom

Review record for the pull request on `fix/347-core-debug-headroom`. It moves
`-DLOG_LOCAL_LEVEL=ESP_LOG_VERBOSE` on `m5stack-core-debug` from the whole image
to furble's own sources, through `build_src_flags` and the new
`patches/furble_log_level.py`. The work is recorded as a follow-up in
[347](347-core-debug-flash-headroom.md).

An independent pre-push review read commit `26cc1d09` against base `8feaf591`.
It ran a `compiledb` build of the env in the worktree and inspected the flags
each file got.

- The define reached all 56 `src/` files and every `lib/` file: furble 31, hal 4,
  blowfish 1, preferences 1.
- It reached none of the 1,154 ESP-IDF files.
- It reached none of M5GFX, M5Unified, TinyGPSPlus or M5PM1.
- It reached none of the 621 local component files.

Copilot review was requested, but it posts no reviews on this fork, so this
record is the only review audit. "Fixed" means the branch changed, in
`72addc90`.

## Blockers

None.

## Should-fix

| Finding | State | Fix |
| :--- | :--- | :--- |
| `patches/furble_log_level.py` had no regression test. Every other patch script has a `patches/test_*.py` that `reproducible.yml` runs. If the path check stopped matching, `lib/` would drop to INFO quietly and the size gate would still pass. | fixed | `patches/test_furble_log_level.py` adds 8 tests. They cover a `lib/` source, a `.pio/libdeps/` source, a `src/` source, a sibling `library/` directory, a symlinked checkout in both directions, and that the script is a no-op without the define. They also check that the callback changes only `lib/` nodes and never the library env's own defines. `reproducible.yml` runs them beside the other patch tests. |
| The plan 347 row in `plans/README.md` did not mention the follow-up. | fixed | The row describes it. |

## Nits

| Finding | State | Fix |
| :--- | :--- | :--- |
| The middleware returns an `FS.File`. That is safe on the archived-library path, but with `lib_archive = no` PlatformIO's `BuildSources()` would pass it to `Object()` again. | fixed | A comment states this. furble uses the default archive path. |
| `$PROJECT_DIR/lib` was hardcoded and ignored a `lib_dir` override. | fixed | The script reads `lib_dir` from the project config and compares real paths. |
| CLAUDE.md named only `lib/furble` and `lib/hal`. | fixed | It says every project library under `lib/`. |

## Confirmed by the review

- **Middleware order:** the middleware runs before the framework's own, which drops `src/` nodes by `srcnode()`. Ours returns those nodes unchanged.
- **Determinism and rebuilds:** it injects no paths, and a flag change is part of the SCons command signature, so incremental builds rebuild.
- **Compile time:** in IDF 5.5 Log V2, a file-level `LOG_LOCAL_LEVEL` above `CONFIG_LOG_MAXIMUM_LEVEL=3` compiles DEBUG and VERBOSE in (`esp_log_level.h:51-59`, `:73`).
- **Runtime:** `log_level.c` does not clamp a tag to that maximum, so `log <tag> verbose` lets those lines through.
- **USB profile:** `m5stack-core-usb-debug` keeps the whole-image flag, so component DEBUG and VERBOSE output stays reachable on the Core there.
- **Scope:** no sdkconfig, budget or other env changed.

## Result

The env goes from 304 bytes of headroom to 22,384 (flash 1,718,416 of
1,740,800), with no feature removed.
