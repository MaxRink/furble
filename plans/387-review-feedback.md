# 387 - Review feedback

The Copilot review of `c9e895c5` on #563 left two threads. Both are closed here.

| # | Source | Finding | Resolution | Evidence |
| ---: | :--- | :--- | :--- | :--- |
| 1 | Copilot review, `src/CMakeLists.txt:100` (thread 4881591190) | The new `esp_driver_gpio` requirement was only appended for `FURBLE_LILYGO`, which the T-Beam environment does not pass, so the T-Beam image could miss the component its own-panel display and AXP2101 code include through `driver/gpio.h`. | Fixed on the published head by `26e20a6d`. The requirement is appended for `FURBLE_LILYGO` and for `FURBLE_HAS_OWN_PANEL`, and `platformio.ini` passes `-DFURBLE_HAS_OWN_PANEL=1` in the T-Beam's `board_build.cmake_extra_args`. The T-Beam compile also sees the compiler-side capability, because `FURBLE_LILYGO_TBEAM_SUPREME` selects `FURBLE_PANEL_128X64`, which sets `FURBLE_HAS_OWN_PANEL`. | `src/CMakeLists.txt:96-106`, `platformio.ini:128`, `include/FurbleBoardCaps.h:191` |
| 2 | Copilot review, `src/FurbleUI.cpp:562` (thread 4881591237) | `Display::begin()` can report a failed own-panel probe, but the UI ctor discarded the result, sized LVGL from `Display::screen().width()`/`height()` and left `displayFlush()` and the other panel calls treating the bus as usable. | Fixed. The ctor keeps the `begin()` result, logs a warning on failure, and sizes LVGL from `Display::uiExtent()`: the live panel extent when ready, else the board's nominal panel geometry clamped to at least 1x1, so a failed probe cannot produce a zero-sized display or negative width arithmetic. `displayFlush()` already returned for an unready panel; the ctor now also disables invalidation, and brightness, touch calibration, level-rotation DMA, sleep and wakeup all go through ready-guarded seam helpers. | `include/FurbleDisplay.h:129-166`, `:234`, `:271-273`, `:284-312`, `src/FurbleDisplay.cpp:475-485`, `src/FurbleUI.cpp:518`, `:565-574`, `:652-656`, `:881`, `:1977`, `:2018`, `:9228-9237` |

## Validation

`cmake -S tests/host -B .pio/host-build`, then
`cmake --build .pio/host-build --target display_probe_test display_policy_test lilygo_family_test`
and `ctest --test-dir .pio/host-build -R '^(display-policy|display-probe|lilygo-family)$' --output-on-failure`
pass 3 of 3. `display-probe` covers the new `Detail::resolveExtent()` helper: a
ready panel keeps its reported size, an unready panel uses the board fallback
even when it reports stale non-zero values, and degenerate fallbacks clamp to
1x1.

`python3 tools/check_format.py --clang-format /opt/homebrew/bin/clang-format`
passes on the 96 changed files, and `python3 tools/check_doc_citations.py`
reports 0 errors after `tools/remap_doc_citations.py` moved the Markdown
citations through this diff.

Limits of this evidence: no host test compiles `src/FurbleUI.cpp` (only the
simulator does, with LVGL and SDL), and this machine's `pio` shim cannot run
because its pipx interpreter is missing, so the T-Beam, T-Deck and Ultra
firmware images and the simulator were not compiled here. The UI guard is
therefore reviewed, not executed; the firmware and simulator CI jobs remain the
compile gate for `src/FurbleUI.cpp`.
