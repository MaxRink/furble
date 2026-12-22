# 402 - Review feedback

The Copilot review of `684a7277` on #562 left three threads on the UC8253
class in `src/FurblePanels.cpp`. The first two were closed on the published head
by `de4242c4`; the third was only partly closed there and is finished here.

| # | Source | Finding | Resolution | Evidence |
| ---: | :--- | :--- | :--- | :--- |
| 1 | Copilot review, `src/FurblePanels.cpp:174` (thread 4881575493) | `sendFullFrame()` loaded the white buffer as DTM2 and DTM1 but never sent `CMD_DRF`, so the initial full-frame transfer only filled controller RAM and the first partial `display()` could leave stale pixels. | Fixed on the published head by `de4242c4`. `sendFullFrame()` waits for BUSY_N, sends `CMD_DRF`, records the send time and only then clears the pending range. `uc8253-panel` asserts exactly one `CMD_DRF` after the initial OLD and NEW transfers. | `src/FurblePanels.cpp:159-175`, `tests/host/uc8253_panel_test.cpp:93-103` |
| 2 | Copilot review, `src/FurblePanels.cpp:233` (thread 4881575537) | A BUSY_N timeout was discarded, so the code could mark `m_PoweredOn` true after an ignored PON and later displays would skip `powerOn()`. | Fixed on the published head by `de4242c4`. `powerOn()` starts with a bounded wait, returns false without writing `CMD_PON` or setting `m_PoweredOn` when it expires, and `display()` returns without a refresh. `uc8253-panel` holds BUSY_N low, checks that no PON or DRF was sent and that the timeout counter moved, then releases BUSY_N and checks that the next display retries the power-on and still flushes the retained range. | `src/FurblePanels.cpp:230-240`, `:262-266`, `tests/host/uc8253_panel_test.cpp:105-127` |
| 3 | Copilot review, `src/FurblePanels.cpp:275` (thread 4881575591) | The refresh path ignored every `waitBusy()`/transfer failure and cleared `_range_mod` afterwards, so a BUSY_N timeout dropped the dirty region and later frames never retried those pixels. | Fixed. `execTransfer()` returns false when either wait before its window or data commands expires, and sends nothing after that point. `closeTransfer()` returns false and keeps `m_RangeOld` when its OLD transfer fails. `display()` returns on any failed wait or transfer and keeps `_range_mod`, so the next call resends OLD and NEW; only a complete refresh assigns `m_RangeOld` and clears the range. | `src/FurblePanels.cpp:489-543`, `:262-292`, `tests/host/uc8253_panel_test.cpp:129-180` |

## Validation

`cmake --build .pio/host-build --target uc8253_panel_test panel_facts_test`,
then `ctest --test-dir .pio/host-build -R '^(panel-facts|uc8253-panel)$'
--output-on-failure` passes 2 of 2. `uc8253-panel` compiles the production
`src/FurblePanels.cpp` with `FURBLE_COMPILE_PANEL_DRIVERS=1` against the minimal
M5GFX doubles in `tests/host/uc8253_stubs/` and drives BUSY_N through
`lgfx::hostSimClock()`.

Mutation: with the published-head source restored, the same binary fails six
assertions — the two "aborts before the ignored command" checks, "issues no
CMD_DRF after a failed transfer", both retained-dirty-range checks, and the
retained OLD range check — and passes with this follow-up applied.

Limits: no board enables the UC8253 class, so no shipped image references it and
the linker drops the driver from every image. After the rebase onto `955d8fad`
the `pio run -e lilygo-tdeck` compile check in section 7 was re-run with
`FURBLE_COMPILE_PANEL_DRIVERS` against the 0.2.27 libdeps already in the tree,
through the PlatformIO core because this machine's `pio` shim has no
interpreter; it builds, and the object carries the UC8253 text. A fresh build
cannot resolve that pin any more (the registry no longer lists 0.2.27), and the
fork CI fails the same way on master head. The driver has one framebuffer, so a
retry after a failed OLD transfer sends the current buffer; `uc8253_panel_test`
verifies the retry sequence, not the bytes a real panel would show.
