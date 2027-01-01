# o2-range-test: `c >= A && c <= B` is one compare

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [A range test is two compares](../plans/perf/perf-range-test-two-compares.md)
**Hidden tests:** 0 files

## Goal

A range test with constant bounds is a subtraction and one unsigned compare. In text scanners this is the inner loop.

## Steps

1. A new fold on the two-compare diamond in `source/opt/ssa/cfg/`: `(unsigned)(x - lo) <= hi - lo`, for `&&` and for the `||` of the two
   opposite compares.
2. Only for the same value read once, both compares of the same signedness, and `lo <= hi`. An empty range is the constant 0; a bound at
   the end of the type is one compare already.
3. Keep `ssa:vrp` able to see the range: run after it, or teach it the new form.

## Done when

- `test_o2_targets.py -k o2-range-test-`: `value` and `branch` (today two compares).
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_select.c](../../tests/ir_tests/o2_select.c) in `test_qemu.py`, at all levels. Passes today and must go on passing. Mistakes
  8 to 11 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-range-test` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- `isalpha`: joining two ranges that differ in one bit (`bic #32`).
- 64-bit values.
