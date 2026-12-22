# ILITEK ILI934x

**Part and package.** ILITEK ILI9342C, ILI9342E and ILI9341, TFT controller and driver
chips with frame memory, COG bumped die. The panel module and its glass are board
specific and were not read, so they are UNVERIFIED.

**Status.** board support. M5GFX drives the panel on `m5stack-core`,
`m5stack-core2` and `m5stack-cores3`, and the Core2 and CoreS3 touch
controllers hang off the same boards.

**Role in furble.** The panel on the Core2, the Core and the CoreS3. A CoreS3
carries an ILI9342C or, from 2026.8.7, an ILI9342E (CoreS3 page, version change
table); M5GFX picks the ILI9342E init from the touch firmware ID and drives both
as `Panel_ILI9342`. The pinned board
support library drives it. furble owns the same sleep dwell as for the ST7789,
because the trap covers both families (`CLAUDE.md`, hardware traps).

**Documents.** [ILI9342C-DS], [ILI9342E-DS], [ILI9341-DS]

## Documents used

| Key | Title | Revision or date | URL | Retrieved | Opened in this change |
| :--- | :--- | :--- | :--- | :--- | :--- |
| ILI9342C-DS | ILI9342C a-Si TFT LCD Single Chip Driver 320RGBx240 Resolution and 262K color Datasheet, document ILI9342C_DTS_V101_20111214 | V101 | <https://m5stack.oss-cn-shenzhen.aliyuncs.com/resource/docs/datasheet/core/ILI9342C-ILITEK.pdf> | 2026-11-25 | Version string and the two sleep command entries |
| ILI9342E-DS | ILI9342E a-Si TFT LCD Single Chip Driver 320RGBx240 Resolution and 262K color, document ILI9342E_DTS_V100_20190816_Normal | V100, 320 pages, sha256 2bcca265 | <https://m5stack-doc.oss-cn-shenzhen.aliyuncs.com/644/ILI9342E.pdf> | 2026-11-28 | Sections 5.2.12 Sleep In and 5.2.13 Sleep Out |
| ILI9341-DS | ILI9341 datasheet, as cited in `docs/power/datasheet-register.md` | No revision string in the cited copy | <https://cdn-shop.adafruit.com/datasheets/ILI9341.pdf> | not retrieved | Nothing |

## Facts furble depends on

| # | Fact | Document and section | Code | State |
| :--- | :--- | :--- | :--- | :--- |
| 1 | Enter Sleep Mode is command 10h | ILI9342C-DS section 8.2.11, page 100 | Reached through `M5.Display.sleep()` at `src/FurbleUI.cpp:1982` | VERIFIED |
| 2 | Sleep Out is command 11h | ILI9342C-DS section 8.2.12, page 101 | Reached through `M5.Display.wakeup()` at `src/FurbleUI.cpp:2016` | VERIFIED |
| 3 | Sleep Out requires 120 ms before the next Sleep In, and 5 ms after Sleep Out before any other command. The rule is one way, from Sleep Out to the next Sleep In | ILI9342C-DS sections 8.2.11 Sleep In (10h) and 8.2.12 Sleep Out (11h), pages 100 and 101 | `src/FurbleUI.cpp:2007` to `:1897` enforces the wait | VERIFIED |
| 4 | The datasheet has no supply current table at all, so every current figure for this panel is a proxy and none is a datasheet value | ILI9342C-DS, checked page by page: the only current figure is the ILEA leakage of about 0.1 uA | `tools/power-model/board-currents.yaml` | VERIFIED |
| 5 | The ILI9342C has no supply current table, so the power model uses an ST7789V analogy for operating current | `docs/power/datasheet-register.md` section 2 | `tools/power-model/board-currents.yaml` | CITED |
| 6 | The ILI9342E needs 120 ms from Sleep Out to the next Sleep In and 120 ms from Sleep In to the next Sleep Out, plus 5 ms after either before the next command, the same pair as the ILI9342C, so furble's two waits cover the CoreS3 on either panel | ILI9342E-DS sections 5.2.12 Sleep In (10h), page 165, and 5.2.13 Sleep Out (11h), page 166 | `UI::sleepDisplay()` and `UI::wakeDisplay()` in `src/FurbleUI.cpp`, no per-board branch | VERIFIED |
| 7 | On the CoreS3 the panel CS is G3, GPIO35 is both the data/command line and the bus MISO and is switched by `cs_control()`, and the reset is AW9523B P1_1 | M5GFX `Panel_M5StackCoreS3` | `src/M5GFX.cpp:519-528`, `:585-608` | VERIFIED |

## Where the code implements it

- `src/FurbleUI.cpp:1979` to `:1863`: waits for the DMA queue, then Sleep In.
- `src/FurbleUI.cpp:2007` to `:1897`: dwell, APB lock, Sleep Out.
- `include/FurbleUI.h:1136`: the dwell constant.

## Citation gaps

| Constant or fact | Driver location | Why no section | Page row |
| :--- | :--- | :--- | :--- |
| none | - | No `lib/hal` driver. The panel commands are issued by the board support library. | - |

## Facts still unverified

- The sleep timing sections of ILI9342C V101. The two command entries were read;
  the timing requirement was not. The one-way timing rule on
  [st7789.md](st7789.md#the-sleep-timing-rule) is REPORTED and applies here by the
  pass's statement, not by a section of the ILI9342C document.
- The ILI9341 standby current, and whether a 9342C may be assumed to match it.
- Which of the two parts each board carries, and the panel resolution that M5GFX
  selects.
- The full ILI9341 revision and its command list. That copy was not opened.

## Touch on the Core2

The Core2 and the CoreS3 are the touch boards, and their FocalTech FT6336U is
driven by M5GFX and M5Unified; [ft6336u.md](ft6336u.md) records the CoreS3
facts. furble consumes the touch events the UI layer receives and holds
no register table for it (`docs/power/datasheet-register.md` section 13.1 names
the part, and the touch column of `docs/supported-hardware.md:16` is the support
claim). Touch calibration values are a furble setting, not a chip register
(`docs/settings-and-controls.md`).

## Open rows

| ID | Missing | Document and section needed | State |
| :--- | :--- | :--- | :--- |
| C-29d | The supply current table, which the datasheet does not carry | ILI9342C-DS has none, so an ILITEK application note or a bench measurement is needed | open, no document exists in the tree |
| C-29e | The FT6336U register map and supply current | FocalTech FT6336U datasheet, register description and supply current table | open, no register is touched by this repository |

## Redistribution

The ILI9342C copy carries an ILITEK copyright notice with no redistribution
grant. The ILI9341 URL is a distributor mirror, and a mirror copy is never
committed. Both are cited and not stored, per the rule in
[README.md](README.md#committed-documents).

[ILI9342C-DS]: https://m5stack.oss-cn-shenzhen.aliyuncs.com/resource/docs/datasheet/core/ILI9342C-ILITEK.pdf
[ILI9342E-DS]: https://m5stack-doc.oss-cn-shenzhen.aliyuncs.com/644/ILI9342E.pdf
[ILI9341-DS]: https://cdn-shop.adafruit.com/datasheets/ILI9341.pdf
