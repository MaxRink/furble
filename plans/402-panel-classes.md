# 402 - Panel classes for controllers M5GFX 0.2.27 does not carry

## 1. Why

The next boards in plans/383 and plans/387 need panels the pinned M5GFX 0.2.27
has no class for. Listing `src/lgfx/v1/panel/` in the pinned library shows
`Panel_CO5300` (hardcoded to the T-Watch Ultra's 410x502), `Panel_AMOLED`,
`Panel_LCD` and three e-paper classes for other controllers, and no ST7796,
RM67162 or UC8253. plans/387 section 5 says a board whose controller is missing
"needs a driver first", and that writing one from a pin list is the
invented-values failure this tree has already had. This plan writes the four
drivers from the controller documents and the vendors' own init code, pins every
number in a host test, and leaves the board wiring to the board PRs.

| Panel | Board | Controller | Base class |
| :--- | :--- | :--- | :--- |
| 2.33 in 222x480 IPS | LilyGO T-LoRa Pager | Sitronix ST7796U (ST7796S command set) | `lgfx::Panel_LCD` |
| 240x536 AMOLED | LilyGO T-Display S3 AMOLED | Raydium RM67162 | `lgfx::Panel_AMOLED` |
| 1.75 in 466x466 AMOLED | Waveshare ESP32-S3-Touch-AMOLED-1.75 | CHIPONE CO5300 | `lgfx::Panel_AMOLED` |
| 3.1 in 240x320 e-paper | LilyGO T-Deck Pro | UltraChip UC8253 on a Good Display GDEQ031T10 | `lgfx::Panel_HasBuffer` |

Upstream LovyanGFX at `dd228d15` has `Panel_ST7796` and `Panel_RM67162`. The
default branch of m5stack/M5GFX (latest release 0.3.0) has neither: on
2026-11-28 its `panel/` directory carries `Panel_CO5300` and no ST7796, RM67162
or UC8253 class. Neither library
carries a UC8253 class or a 466x466 CO5300, so moving the pinned library would
not remove the work, and it is a separate change with its own size review.

## 2. Design

- `include/FurblePanelFacts.h` is pure: no M5GFX, no ESP-IDF. It holds the init
  lists in M5GFX's encoding, the native geometry, the rotation support mask, the
  window offset rules of `Panel_LCD` and `Panel_AMOLED`, the flush rounder, the
  clocks and the reset timing. Every number carries its datasheet section and
  page or its vendor source line at a pinned commit.
- `include/FurblePanels.h` holds the four `lgfx` classes in `Furble::Display`.
  They return the facts tables and add no numbers. Three are header only;
  `PanelUC8253` is implemented in `src/FurblePanels.cpp`.
- Each class is behind its own capability macro in `include/FurbleBoardCaps.h`:
  `FURBLE_HAS_PANEL_ST7796`, `FURBLE_HAS_PANEL_RM67162`,
  `FURBLE_HAS_PANEL_CO5300_466` and `FURBLE_HAS_PANEL_UC8253`. All four are 0.
  They are driver capabilities, separate from the `FURBLE_PANEL_` layout tiers,
  because a board picks one of each. A board PR adds its identity macro to the
  one it needs. `FURBLE_COMPILE_PANEL_DRIVERS` turns all four on for the
  compile-only check and is set by no environment.
- `tests/host/panel_facts_test.cpp` (`panel-facts`) decodes each init list,
  checks the ST7796 table and offsets against the vendor's own rotation table,
  checks the CO5300 rotation fallback, and drives the rounder over a grid of
  windows at every supported rotation, asserting each result is aligned in the
  controller's coordinates and stays inside the panel.

Attribution: the ST7796 class adapts LovyanGFX's `Panel_ST7796` and the UC8253
class follows M5GFX's `Panel_GDEW0154M09`; both are Lovyan GFX under the FreeBSD
licence, and the header and source say so with the author and contributors. The
init lists are the vendors', not LovyanGFX's. GxEPD2 (GPL-3.0) was read only to
cross-check the UC8253 sequence; no code was taken from it.

## 3. Per panel

### ST7796 on the T-LoRa Pager ([docs/components/st7796.md](../docs/components/st7796.md))

- Geometry: memory 320x480 (ST7796S V1.0 page 1), glass 222x480 at column 49
  (LilyGoLib `1189726f` `pins_arduino.h`, `rotation_config`). 49 is centred, so
  `Panel_LCD`'s mirrored offset is 49 at every rotation; the test checks the
  driven size and the window offset against all four vendor rows.
- Rotations: all four in hardware (MADCTL MY, MX, MV, 9.2.28 p183). The vendor's
  MADCTL is M5GFX's sequence with MX inverted, so `getMadCtl()` is overridden.
  M5GFX rotation r is the vendor's rotation (r + 1) mod 4: rotation 0 is the
  upright 222x480 portrait, rotation 3 the vendor's default landscape (0xE8).
- Colour: BGR on every vendor row, so `rgb_order` false; INVON at the end of the
  vendor list, so `invert` true.
- Alignment: none; any window.
- Clock: TSCYCW 66 ns, about 15 MHz write, TSCYCR 150 ns read (7.4.3 p54). The
  vendor writes at 80 MHz. The board PR chooses, on the bus it shares with the
  SD card and the radio.
- Init: the vendor's 19 entries (`LilyGo_LoRa_Pager.cpp` 357 to 377), each cited
  to its section. Deviation: E0 and E1 carry 14 parameters as the datasheet
  lists, not the vendor's 15 with a zero pad. DFC keeps the vendor's and the
  datasheet's default 80h 02h 3Bh; upstream LovyanGFX's 22h would reverse the
  source scan.

### RM67162 on the T-Display S3 AMOLED ([docs/components/rm67162.md](../docs/components/rm67162.md))

- Geometry: 240x536 at no offset (T-Display-S3-AMOLED `edd13333`
  `pins_config.h`). The datasheet's resolution list has no such mode.
- Rotations: all four (MADCTR MY, MX, MV, page 85). The datasheet's comment
  column states MV backwards; the vendor's landscape is MX plus MV, which is what
  `Panel_AMOLED::update_madctl()` writes, and the code follows the vendor.
- Alignment: even start and even width on both axes (CASET p68, RASET p70).
- Clock: 20 ns write cycle on the 3-wire table (7.6.1 p132), no quad-SPI table.
  The vendor runs 75 MHz.
- Reset: tRESW 10 us, 120 ms complete (7.6.3 p136). The vendor holds 300 ms low
  and 200 ms high. The board's start() pulses it, as `QspiPanel` does today.
- Init: the vendor's factory quad-SPI list plus FEh 00h first. Upstream
  LovyanGFX's OVSS writes on pages 5 and 1 are not in the vendor's list and are
  not sent.

### CO5300 466x466 on the Waveshare AMOLED 1.75 ([docs/components/co5300.md](../docs/components/co5300.md))

- Geometry: 466x466 at column 6 in 480x480 memory (Waveshare `54816190`
  `01_HelloWorld.ino` lines 10 and 11; CO5300 V0.01 page 6).
- Rotations: 0 only. MADCTL has MY and MX and no MV (7.5.29 p172), so 1 and
  3 do not exist. Rotation 2 does, but MY and MX mirror the whole 480x480
  memory and `Panel_AMOLED::setRotation()` never mirrors the offset, and this
  glass is off centre: rotation 2 would need column 8 and row 14 where the base
  class keeps 6 and 0. Waveshare never drives it. `setRotation()` maps every
  request, flips included, to 0, and the UI rotates in software. The computed
  8 and 14 are recorded UNVERIFIED for a bench to enable later. The same MADCTL
  fact makes the T-Watch Ultra's rotation 1 wrong; that is the T-Watch row's
  open item and is not changed here.
- Alignment: even start and even width on both axes (7.5.21 p159, 7.5.22 p161).
  The offset 6 keeps CASET even.
- Clock: 20 ns write, and note 3 caps quad-SPI RGB transfers at 50 MHz (6.4.1
  p107).
- Reset: tRESW 10 us, 120 ms complete (6.6 p116).
- Init: Waveshare's `co5300_init_operations`, each command cited. It programs no
  window; M5GFX's `Panel_CO5300` list programs the T-Watch Ultra's 22 to 431,
  which is why this is a sibling class and not a subclass.

### UC8253 on the T-Deck Pro ([docs/components/uc8253.md](../docs/components/uc8253.md))

- Geometry: 240 sources by 320 gates, one bit per pixel (GDEQ031T10 1.3 p5).
- Rotations: all four, in the host buffer; the controller never sees one.
- Alignment: eight columns (PTL banks, UC8253 p37), any row.
- Clock: 4-SPI write cycle 100 ns, 10 MHz (GDEQ031T10 3.5 p15).
- Busy: BUSY_N low while working, and a command during a refresh is ignored
  (p46), so the wait is bounded at twice the 3 s full refresh (GDEQ031T10 3.2
  p12) rather than M5GFX's one second.
- Init, in the module flow's order (GDEQ031T10 page 16): reset (the PSR soft
  reset, RST_N 0, at least 50 us), PON, BUSY_N, then PSR 1Fh 0Dh, TRES 240x320
  and CDI D7h. Three lists with a bounded BUSY_N wait after each, including the
  soft reset.
- Deviations from M5GFX's `Panel_GDEW0154M09`, which the structure follows:
  PSR 1Fh (KW mode) where the module flow writes 0Fh (KWR, where DTM2 is red);
  the PTL end byte carries 111 in its low bits as the table requires, where M5GFX
  sends 000; no deep sleep without a reset line, because only a hardware reset
  ends it (p20) and the T-Deck Pro wires none; no frame or row sized buffer on
  the caller's stack, where M5GFX uses `alloca`; PON is re-sent by `display()`
  after a power save.

## 3a. Pre-push review, 2026-11-28

An independent review of `521680b3` checked 57 facts: 54 matched, 3 did not,
and no blocker. Every item was verified against the code and the documents and
fixed in the follow-up commit.

| # | Finding | Verified | Fix |
| :--- | :--- | :--- | :--- |
| 1 | CO5300 466 rotation 2 keeps offset 6, 0 while MY and MX mirror the 480x480 memory; the glass needs 8, 14 | yes: `Panel_AMOLED::setRotation()` sets `_colstart = ox` unmirrored; 480 - 466 - 6 = 8, 480 - 466 = 14 | rotation 0 only, every request mapped to 0 and pinned by the test; 8 and 14 recorded UNVERIFIED; Waveshare's flip bits 02h and 05h recorded as a conflict with page 172's don't-care bits |
| 2 | UC8253 power save and sleep leave the power-down CDI (F7h, E7h), and `display()`'s automatic PON never restored the normal one | yes | `powerOn()` writes the normal CDI before every PON |
| 3 | PTL needs HRED > HRST and VRED > VRST (page 37); a one-bank or one-row window broke it | yes | `Panel::ptlWindow()` widens by one bank or row, inward at the far edge, and the data covers the widened window; tested one-bank, one-row, edges, exhaustively |
| 4 | `display(x, y, w, h)` merged a logical window into the native range, so rotation 1 could reach past bank 1Dh | yes, inherited from M5GFX's `Panel_GDEW0154M09` | `Panel::rotateToNative()`, the rule of `Panel_HasBuffer::_rotate_pos()`, tested at all eight rotations against a per-pixel reference |
| a | Waking with a reset line called `init(true)`: a 9.6 KB reallocation and an uninitialised send | yes | `wake()` pulses RST_N and restarts the controller in place; `init()` clears the buffer to white once |
| b | The init comment claimed the page 16 flow but used another order | yes | reordered to the flow |
| c | No BUSY_N wait after the soft reset | yes | bounded wait after each list |
| d | RM67162 COLMOD 55h against page 90's 0111 0 IFPF pattern; the ST7796 vendor list sends a stray 00h after INVON and DISPON | yes, page 90 default 77h; vendor SPI list 75h, quad list 55h | 75h in the list and a `setColorDepth()` override (`Panel_AMOLED` writes 55h at init); the ST7796 parameter drop recorded as a deviation |
| e | A busy wait that expires is silent, and the 6 s bound is unjustified across 0 to 50 C | yes, the documents give 25 C only | logged with `ESP_LOGE` and counted (`busyTimeouts()`); the bound is recorded UNVERIFIED at the cold end |
| f | No host coverage of the UC8253 window and CDI logic | yes | the pure parts moved to the facts header (`ptlWindow()`, `ptlBytes()`, `uc8253Cdi()`, `rotateToNative()`) and `panel-facts` covers them |

## 4. What the board PR still owes

- Bus, CS, DC, RST, TE and backlight pins from its facts row, and the clock.
- The reset pulse for the two AMOLEDs, from the constants here.
- `Panel::alignOutward()` in LVGL's invalidate event for the RM67162, the CO5300
  and the UC8253, with the steps in the facts header.
- The rotation the UI draws in; on the CO5300 a software rotation for landscape.
- For the UC8253, a flush design that does not hold the UI task for a refresh.

## 5. UNVERIFIED

1. Every class on hardware. None has run on a board.
2. ST7796U against ST7796S: no ST7796U document was found.
3. The Pager's `rgb_order`, `invert`, upright rotation and read dummy cycles.
4. The ST7796 and RM67162 clocks the vendors use, above the documented limits.
5. RM67162 MV polarity (the datasheet comment against the vendor code) and the
   240x536 mode, which the datasheet does not list.
6. The CO5300 466 offset and orientation on a real Waveshare board, the
   mirrored 8 and 14 that rotation 2 would need, Waveshare's flip bits, and
   whether V0.00 and V0.01 differ where V0.01 is cited.
7. UC8253 partial refresh time and quality with the OTP LUT, and whether the
   fast and partial modes need GxEPD2's temperature override.
8. M5GFX's 320 ms refresh gap and 300 ms quality settle on the UC8253.
9. The UC8253 6 s busy bound at 0 C; refresh times are documented at 25 C only.

## 6. Sources

Datasheets, retrieved 2026-11-28, cited and not stored:

- Sitronix ST7796S V1.0, <https://dl.espressif.com/dl/schematics/ST7796S_SPEC_V1.0.pdf>, sha256 212f7a8e.
- Raydium RM67162 Rev 0.0, T-Display-S3-AMOLED `datasheet/RM67162 DataSheet_V0.0.pdf` at `edd133335c9f7c38d1e9be2d0eb67371f1f6428e`, sha256 17174059.
- CHIPONE CO5300 V0.01, <https://files.waveshare.com/wiki/common/Co5300_Datasheet.pdf>, sha256 2ad0461a.
- UltraChip UC8253c_A0.6 and Good Display GDEQ031T10 1.0, T-Deck-Pro `hardware/` at `53bcfa593b1df064894a8efc5a7e15e4524b09d2`, sha256 bee25538 and ae78f9aa.

Code, pinned:

- LilyGoLib `1189726f8bd76e436ded757ac4e6136889c98740`.
- T-Display-S3-AMOLED `edd133335c9f7c38d1e9be2d0eb67371f1f6428e`.
- T-Deck-Pro `53bcfa593b1df064894a8efc5a7e15e4524b09d2`.
- waveshareteam/ESP32-S3-Touch-AMOLED-1.75 `54816190c194c3a9cf612f85063899c89b18a776`.
- LovyanGFX `dd228d15a03900ce658fd62e120dc7cc489915dd`.
- GxEPD2 `de82887e77a78528ea386e68bba2cb0291d2c319` (GPL-3.0, read only).
- M5GFX 0.2.27, the pinned library.

## 7. Implementation state

Implemented on `feat/402-panel-classes`. No board selects a class, so no
shipped image changes.

Verification, 2026-11-28:

- Host: `panel-facts` passes, alone and under ASan and UBSan; the full host
  suite passes, 239 of 239.
- Compile check: `PLATFORMIO_BUILD_FLAGS=-DFURBLE_COMPILE_PANEL_DRIVERS pio run
  -e lilygo-tdeck` builds with all four classes on, with no warning from the new
  files. `FurblePanels.cpp.o` then carries 4,450 bytes of UC8253 text, which the
  linker drops because nothing references it. The first attempt failed
  `-Werror=dangling-pointer` in `readRect()`; the chunk pointer is now put back
  before the function returns.
- Image unchanged: `origin/master` and this branch, built back to back in one
  tree with `FURBLE_VERSION=p402`, give the same `lilygo-tdeck` section sizes,
  text symbol addresses and symbol sizes (Flash 1,915,645 bytes, RAM 47,384
  bytes). A first master build in the fresh worktree was 84 bytes smaller in
  `.flash.text`, all of it Xtensa call and instruction relaxation in four UI
  functions; the master rebuild reproduced the branch, so that difference is
  build history, not this change.
- `python3 tools/check_doc_citations.py`: 0 errors.
  `python3 tools/pre_review.py --base origin/master`: 14 gates pass. The first
  run failed the coupling ratchet because the facts header's include guard
  matched the `FURBLE_PANEL_` capability pattern; it is `FURBLE_PANELFACTS_H`.

Follow-up after the pre-push review (section 3a), 2026-11-28:

- `panel-facts` passes, alone and under ASan and UBSan, with the new UC8253
  window, rotation and CDI cases. Six mutations of the facts header (no bank
  widening, no row widening, no column mirror, CO5300 rotation 2 allowed, CDI
  inversion dropped, RM67162 COLMOD 55h) each fail it.
- The `FURBLE_COMPILE_PANEL_DRIVERS` compile check builds with no warning from
  the new files; `FurblePanels.cpp.o` carries 5,055 bytes of UC8253 text, none
  of it linked.
- Image unchanged: this branch against the `origin/master` rebuild in the same
  tree gives identical section sizes and symbol sizes (Flash 1,915,645 bytes,
  RAM 47,384 bytes).
- `check_doc_citations.py` 0 errors; `pre_review.py --base origin/master` 14
  gates pass.

## 8. Published-head review follow-up, 2026-12-11

The Copilot review of `684a7277` left three threads on the UC8253 class; the
first was fixed on the published head in `de4242c4` and the second was already
addressed by that commit. The third was only partly addressed, so this follow-up
finishes it. Rows and evidence are in
[402-review-feedback.md](402-review-feedback.md).

- `sendFullFrame()` now issues `CMD_DRF` after the OLD and NEW transfers and
  records the send time, so the initial frame actually reaches the glass.
- `powerOn()` returns false and leaves `m_PoweredOn` false when the wait before
  PON expires, so the next `display()` retries it.
- `execTransfer()` and `closeTransfer()` return false when a BUSY_N wait
  expires, aborting before commands the controller would ignore and keeping
  `m_RangeOld`/`_range_mod` for the next refresh.

Verification, 2026-12-22:

- `uc8253-panel` compiles `src/FurblePanels.cpp` with
  `FURBLE_COMPILE_PANEL_DRIVERS=1` against `tests/host/uc8253_stubs/` and passes,
  together with `panel-facts`. Reverting the source to the published head fails
  the retry and no-ignored-command assertions.
- Rebased onto `origin/master` (`955d8fad`, the CoreS3 port) on 2026-12-22. The
  only conflict was in `CLAUDE.md`: master's `m5stack-cores3` bullet and this
  plan's panel-classes bullet both follow the T-Beam bullet, so both are kept,
  the board bullet first.
- `uc8253-panel` compiles `src/FurblePanels.cpp`, so the
  `src/FurblePanels.cpp` line in `tests/build_inventory_exemptions.json` became
  a redundant exemption and failed `tests/test_build_inventory.py`. The line is
  removed; the inventory gate passes with the host target covering the source.
- Host: the full plain suite passes 241 of 241; `panel-facts` and `uc8253-panel`
  also pass under `tools/run_sanitized_host_tests.sh` (ASan and UBSan).
- Static: `check_static_analysis.py --skip-clang-tidy` passes on the changed
  files, and clang-tidy on `src/FurblePanels.cpp` against the host database is
  clean. The full matrix is not run here: this machine has no simulator compile
  database and no firmware database for the panel classes.
- Compile check: `PLATFORMIO_BUILD_FLAGS=-DFURBLE_COMPILE_PANEL_DRIVERS
  FURBLE_VERSION=dev FURBLE_TEST=0 pio run -e lilygo-tdeck` builds from a
  libdeps tree that still holds M5GFX 0.2.27. The `pio` shim's interpreter is
  missing on this machine, so the command ran through the PlatformIO core with
  its own Python. `FurblePanels.cpp.o` carries 5,144 bytes of UC8253 text and
  32 defined `PanelUC8253` symbols; the linked image names none of them because
  nothing references the class.
- CI is red on this head and on master head `955d8fad` for a reason outside
  this branch: the PlatformIO registry no longer lists M5GFX 0.2.27 (it lists
  0.2.35, 0.2.36, 0.3.0 and 0.3.1), so a fresh build resolves 0.3.1 and
  `patches/m5gfx_board_noprobe.patch` fails to apply. The pin has to move
  before any build check can pass.
- Not run: the simulator.
- Open risk: the driver has one framebuffer, so a retry after a failed OLD
  transfer sends the current buffer even if a newer draw already overwrote the
  pixels. `uc8253_panel_test` verifies the retry sequence, not the bytes a panel
  would show.
