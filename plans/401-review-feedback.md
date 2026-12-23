# 401 - Review feedback

One published-head review thread on `89a15283`.

| # | Source | Finding | Resolution | Evidence |
| ---: | :--- | :--- | :--- | :--- |
| 1 | Copilot review, `lib/hal/CST9217.cpp:140` (thread 4908613724) | `decodeFrame()` accepted a zero-point frame as valid because the count check only rejected counts above `MAX_POINTS`. A frame carrying the ACK marker and count 0 was reported as a successful empty sample, contrary to the header's sane-count contract and to the pinned vendor decoder, which rejects `numPoints == 0` too. | Fixed. The count check rejects zero along with counts above `MAX_POINTS`; the cover gesture still returns before it. `hal-drivers` asserts the decoder result and drives `CST9217::read()` over a fake I2C port that serves a zero-point ACK frame, checking that the frame is still acknowledged and the previous sample is replaced by an invalid empty one. | `lib/hal/CST9217.cpp:137-143`, `tests/host/hal_drivers_test.cpp:1588-1592`, `:1680-1690` |

The earlier `AXP2101::setDcdcVoltage()` finding (thread 4881642520) is already
fixed on the published head: the switch refuses any rail other than DCDC3 and
DCDC4 before `railBit()` is evaluated, and
`tests/host/hal_drivers_test.cpp:848-855` covers the out-of-range cast.

## Validation

`cmake --build .pio/host-build --target hal_drivers_test`, then
`ctest --test-dir .pio/host-build -R '^hal-drivers$' --output-on-failure`
passes 1 of 1 (437 checks in the test's own output). Mutation: with the zero
count allowed again, the run fails at "cst9217 zero points is invalid no-data,
matching the vendor decoder" and "cst9217 a zero-point ACK frame replaces the
previous touch with no data", and passes with the check restored.

`python3 tools/check_doc_citations.py` reports 0 errors after
`tools/remap_doc_citations.py` moved the `CST9217.cpp` and
`tests/host/hal_drivers_test.cpp` citations through this diff.
