# UI screenshot audit

This audit is driven by the rendered simulator screenshots, not by source-only
layout assumptions. Every image referenced here is a model render from the SDL
host simulator using synthetic fixtures (`fauxny`, `gps`, `saved_camera`, `imu`
and the optional capability flags); no real camera, token, Wi-Fi credential or
physical panel was used. The companion screen-by-screen tour is the
[UI walkthrough](../ui-walkthrough.md).

## Scope and method

- Built the simulator for all six modeled panels: M5StickS3 135x240, M5StickC
  80x160, M5Stack Core 320x240, LilyGO T-Deck 320x240, LilyGO T-Watch Ultra
  410x502 and LilyGO T-Beam Supreme 128x64.
- Captured the complete default-theme page set for every panel under
  `docs/img/<board>/pages/`, the representative Default/Dark/Mono Furble gallery
  under `docs/img/<board>/<theme>/`, the boot splash per board, and the existing
  StickS3 dark/scroll/text-size/volume detail sets with
  `sim/scripts/docs-capture.sh`.
- Captured the error and empty states used below under `docs/img/states/` and
  the Core no-GPS state from its page set.
- Measured the rendered RGB565 values for contrast, inspected label boxes and
  the simulator's `ui.cut_labels`, `ui.label_overlaps`, `ui.overflow`,
  `ui.scroll_top`, `ui.scroll_bottom` and `ui.focus_overlaps` queries, and
  re-captured every affected screenshot after each fix.
- No hardware claim is made. The LilyGO images have never run on a device, the
  T-Beam simulator renders colour at 128x64 rather than the 1-bit SH1106 output,
  and the CST9217 and GT911 touch drivers added upstream are host-tested
  groundwork that is not wired into any board image yet. The T-Deck reports
  battery voltage only from its GPIO4 divider; no level, current or charge state
  is shown.

## Findings summary

| Priority | Finding | Status |
| :--- | :--- | :--- |
| BLOCKING | 128x64 T-Beam chrome left roughly one clipped row; labels and icons were unreadable | Fixed with a compact 128x64 layout tier |
| BLOCKING | 320x240 Core/T-Deck Settings grid clipped every name under its icon | Fixed with content-sized grid rows |
| SHOULD FIX | 320x240 Main and Connected grids split short names onto a lone final letter and clipped four Connected labels | Fixed with the existing 16 px grid face at -1 px tracking, 2 px cell padding and content rows |
| SHOULD FIX | Focused rows failed contrast: white on blue was 3.1:1, white on Mono orange was 2.1:1, and the Mono focused icon disappeared into its own fill | Fixed with darker focus fills and white Mono icons |
| SHOULD FIX | GPS Data showed year-2000 zeros and a huge `ago` value without a valid fix | Fixed with explicit no-fix placeholders |
| SHOULD FIX | The 135 px Settings row wrapped `Sensors` as `Sensor` / `s` | Fixed by reclaiming narrow-row horizontal padding and icon gap |
| SHOULD FIX | 135 px mid-word wraps remain on Feedback rows, and long page titles clip | Open; recorded below |
| SHOULD FIX | T-Watch Ultra uses the compact row scale on a 410x502 AMOLED; its CST9217 driver groundwork is not wired | Open; recorded below |
| NIT | T-Beam simulator used the StickS3 M5GFX board identity, adding the Stick Legend page and three legend indicators | Fixed by the upstream `board_M5StampS3` mapping; T-Beam page set reduced to 54 pages |
| NIT | Simulator colour renders on the 128x64 T-Beam do not prove 1-bit OLED readability | Residual hardware limitation |

## Resolved findings

### BLOCKING: 128x64 T-Beam content was clipped away

Before the change, the 128x64 render used the normal 24 px menu icons and 16 px
text with a roughly 20-23 px header and a 26 px navigation band. The content
viewport was only about 17-19 px tall, less than one 24 px icon row plus its
padding: the first row was partly cut, only one entry was visible, and OCR of
the main and settings frames returned fragments rather than labels. Pages such
as Settings showed a title and little else.

The compact 128x64 tier in `FurbleUI.cpp` and `FurbleUI.h` now uses:

- a one-line header at the 10 px metric font and 10 px status icons;
- 10 px menu icons, zero vertical row padding and a 2 px icon/label gap;
- a 10 px menu face at Small/Normal and 12 px at Large;
- 10 px navigation indicators in the shorter navigation band;
- compact switch sizing on Settings rows.

After capture, the content viewport is 37-39 px tall and shows three complete
menu rows on Main (`Connect`, `Scan`/focused, `Delete` with the next row
scrolling in). The `ui.cut_labels` query is 0 on Main, Settings, Display,
Features, Connected and Remote, and labels no longer draw outside their cells.
All pages still scroll on this tiny panel, which is expected; the hardware
1-bit panel and its contrast remain an untested bench check.

### BLOCKING: 320x240 Settings grid names were invisible

On the 320x240 Core and T-Deck, the Settings page used four equal-height
`LV_GRID_FR(1)` rows at the default text size. Each cell was about 45 px tall
while the icon is 48 px and the name adds another line, so the names were
clipped below the icon and the screen looked like a grid of icons alone. The
same equal-row rule clipped four Connected-grid labels (`ui.cut_labels` read 4)
and made Main scroll for labels that needed two lines.

The fix makes every 320x240 grid row content-sized, tightens the cell padding
(2 px sides/top/bottom, 2 px icon/label gap), and keeps the existing 16 px grid
label face at Small and Normal with -1 px letter spacing (Large keeps the
chosen larger face and scrolls). Measured after capture on Core and T-Deck:

| Page | Before | After |
| :--- | :--- | :--- |
| Main | `Connect` → `Connec` / `t`; `ui.overflow yes` (non-touch); orphan letters | Single-line 16 px labels with -1 px tracking; `ui.cut_labels 0`; `ui.overflow no` |
| Settings | Names clipped away; no label text visible | All names visible under their icons; page scrolls cleanly (`ui.scroll_top 0`, `ui.scroll_bottom 0`, `ui.cut_labels 0`, `ui.label_overlaps 0`) |
| Connected | `ui.cut_labels 4`; four two-line names clipped | `ui.cut_labels 0`; `ui.label_overlaps 0`; `ui.overflow no` |

Evidence: `docs/img/core/pages/main.png`, `settings.png`, `connected.png` and
the matching `docs/img/tdeck/pages/` files; before/after images were compared at
the same panel geometry.

### SHOULD FIX: focus contrast and Mono icon visibility

Measured on the rendered RGB565 pixels (WCAG relative-luminance ratio against
white):

| Element | Before | After |
| :--- | :--- | :--- |
| Default / Dark focused row and buttons | `#2196F3` (33,150,247) + white = **3.10:1** | `#1976D2` (24,117,214) + white = **4.61:1** |
| Mono Furble focused row and buttons | `#FF9A00` (255,154,0) + white = **2.13:1** | `#C45000` (198,81,0) + white = **4.59:1** |
| Mono focused icon | Recoloured to the same orange as the fill, visually disappearing (focus row icon area was almost entirely fill colour) | White icon on dark orange = **4.59:1** |
| Default focus outline on white | Orange (255,154,0) = **2.13:1** | Dark orange (231,81,0) = **3.77:1** (above the 3:1 non-text threshold) |

Dark theme keeps its green outline (16.2:1 on black), and Mono keeps white
outlines. The same primary colours drive selected roller rows, buttons and
switches, so the contrast improvement applies to every focused or selected
control, not only menu rows.

### SHOULD FIX: GPS Data no-fix placeholders

Before the fix, a board without a GPS UART (M5Stack Core) or any receiver
before its first fix rendered the zeroed TinyGPSPlus defaults and a saturated
age: `4294967s ago`, `0 satellites`, `0.0 km/h`, `0.00000°`, `0.00 m`,
`2000-00-00 00:00:00`. The healthy StickS3 capture was unaffected.

After the fix the page keeps the same rows and object count but uses explicit
empty-state values when the corresponding validity flag is false: `no fix`,
`-- km/h`, `--°`, `-- m` and `--`, while `0 satellites`, `none nmea n/a` and
the receiver cycle state (`detecting`/`absent`/`disabled`) still report what
the receiver is doing. The healthy fix capture still shows `0s ago`,
`8 satellites`, `42.0 km/h`, `48.11730°`, `11.51667°`, `545.40 m` and the
fixture date/time. Evidence: `docs/img/core/pages/gps-data.png` versus
`docs/img/gps-data.png`; `ui.visible_objects` and the hold-default scenario
remain unchanged.

### SHOULD FIX: 135 px `Sensors` wrap

On the 135x240 StickS3, the Settings root reserved the floating right indicator
column and left the `Sensors` label only enough room for `Sensor` plus an
orphaned `s` on a second line. Reclaiming narrow-row horizontal padding from
10 px to 6 px and the icon/label gap from 10 px to 2 px fits the whole word on
one line (`55x30` box before, `63x12` box after), while the existing 135 px
layout scenarios still report `ui.cut_labels 0` and `ui.label_overlaps 0`.

## Open findings and residual limitations

### SHOULD FIX: narrow-panel mid-word wraps and clipped titles

Several 135 px pages still wrap inside a word or clip a long page title:
`Settings` > `Feedback` breaks `Output` into `Out` / `put`, the Feedback Events
rows split `Shutter fired` and `Countdown` mid-word under the floating legend
band, and long titles clip without an ellipsis (`Assisted start` shows as
`Assisted st`, `Constellation` as `Constellati`, `Satellites` wraps). A safe
follow-up is to give flex-row labels a minimum content width so the switch or
roller wraps to the next line, and to enable ellipsis on the shared menu title
label; both change row heights and scroll contracts across several certified
layout scenarios, so they were left out of this screenshot pass rather than
risking a partial fix.

### SHOULD FIX: T-Watch Ultra density

The 410x502 AMOLED captures use the same 24 px icons and compact margins as the
smaller panels, leaving most of the tall portrait panel empty; Settings and
menus occupy only the top portion. This is usable and consistent, but a
dedicated 410x502 density tier (larger rows/icons or centred width) is a design
change, not a safe spacing tweak. The CST9217 touch driver and its I2C port
adapter now exist as host-tested groundwork in `lib/hal` and the HAL, but
neither is wired into the T-Watch image yet, so no touch interaction is shown
or claimed.

### NIT and hardware limits

- The T-Deck, T-Watch Ultra and T-Beam Supreme images have not run on hardware.
  The T-Deck/T-Beam/T-Watch captures enable the simulator optional-hardware
  flags for IR, Feedback and Storage; those pages illustrate UI states, not the
  fitted peripherals of each board.
- The T-Deck reports battery voltage only through the modelled GPIO4 divider;
  no percentage, current or charge state is claimed, so Low battery and Auto off
  stay off. The T-Deck Plus GT911 driver and the T-Watch Ultra CST9217 driver
  and port adapter are host-tested groundwork only; neither is wired into a
  board image or exercised as touch UI.
- The simulator renders RGB565 at 128x64 and does not threshold to the SH1106's
  1-bit output. Compact layout fit is verified at the geometry; actual OLED
  contrast, ghosting and 1-bit font legibility remain hardware checks.
- The 80x160 StickC and 135x240 StickS3 remain the only panels with complete
  dark/scroll/text-size detail sets; the other four panels have full default
  page sets and representative three-theme galleries.
- The 80x160 GPS Data page intentionally omits the two receiver detail rows
  because the page has no focusable control to scroll them; raw NMEA carries
  those fields there.

### Build size: m5stack-core-debug flash slot

The PR's initial capture pass pulled the 14 px LVGL font face into the
m5stack-core-debug image to fit the 320x240 grid labels, which pushed
`firmware.bin` over the 1,740,800-byte two-OTA slot. The grid now keeps the
existing 16 px face with -1 px letter spacing and 2 px cell padding, so no new
font data is linked. The firmware was rebuilt after the rebase onto `4e7da6f7`:
`tools/check_size_budget.py --env m5stack-core-debug` reports flash
1,727,648/1,740,800 (13,152 bytes free), dram 56,236/57,344 and iram
118,496/119,808. The same image without this branch's FurbleUI changes measured
1,727,664 bytes, so the final UI changes are 16 bytes smaller than upstream.
The 80x160 GPS date/time branch no longer declares an unused `hasDateTime`
local, removing the warning on that build.

## Screenshot storage

The simulator writes stored-deflate PNGs (about 97 KB for 135x240 and 618 KB for
410x502). `tools/optimize_png.py` recompresses the same decoded scanlines with
zlib level 9 and verifies the round trip before replacing the file. The docs
capture pass rewrote 663 fresh working files from about 124 MB to about
2.6 MB losslessly; the complete committed `docs/img` tree is 677 PNGs totalling
2,706,869 bytes (2.7 MB), with `docs/wiki/img` synced from the same primary
files.

## Reproduction and validation

Reproduce the images with:

```sh
FURBLE_DEP_ROOT=<m5stick-s3 libdeps> FURBLE_LVGL_DIR=<lvgl-9.4.0> \
  sh sim/scripts/docs-capture.sh
```

Validation run for this change:

- Simulator builds for all six panels (M5StickS3, M5StickC, M5Stack Core,
  T-Deck, T-Watch Ultra, T-Beam Supreme) completed with `sim/build.sh`, and
  `sim/scripts/docs-capture.sh` recaptured the full matrix (677 PNGs, 2.7 MB,
  including the T-Deck voltage-only battery page and the 54-page T-Beam set
  without the removed Legend artifact) with `tools/optimize_png.py` reporting
  663 rewritten and 0 skipped.
- Simulator scenarios passed: `core-icon-grid`, `core-icon-grid-large`,
  `core-connected-grid`, `core-connected-grid-large`, `core-notouch-layout`,
  `page-matrix` (Core, StickS3 and StickC), `overflow-sweep`,
  `legend-absent-core`, `stick-notouch-layout-135`, `stick-notouch-layout-80`,
  `gps-speed-coords`, `gps-receiver-detail`, `gps-uart-install-failure`,
  `gps-hold-default-off`, `gps-no-receiver`, `display-settings-pages`,
  `menu-focus-outline`, `tbeam-supreme-l76k` and `tbeam-supreme-m10s`.
- Host CTest subset passed 11/11: `ui-memory`, `display-probe`,
  `board-profile`, `board-profile-tbeam`, `gps-format`, `gps-fix-freshness`,
  `text-size-policy`, `text-size-policy-stickc`, `panel-facts`,
  `headless-ui-contract` and `settings-table`.
- Documentation and datasheet citation gates passed after
  `python3 tools/remap_doc_citations.py --from origin/master`, and
  `sh sim/scripts/check-doc-tokens.sh --links`, `python3 tools/check_sim_scenarios.py`
  and `python3 tools/check_sim_coverage.py` passed.
- `python3 tools/pre_review.py --base origin/master` passed all 14 pre-review
  gates: whitespace, diff hygiene, settings contracts, clang-format (21.1.8),
  C++ safety, CI workflow contract, simulator scenario manifest, simulator
  hardware coverage, simulator heap escape, coupling ratchet, datasheet
  citations, M5GFX board pinning, documentation citations and the 373 scanner
  unit tests. The documentation citation pass follows a remap of 575 citations
  in 98 files after the `FurbleUI.cpp` and `FurbleUI.h` line shifts.
- The local `feat/lilygo-followups` branch was left unmerged and its screenshots
  are not included; this pass is based on `origin/master`.
