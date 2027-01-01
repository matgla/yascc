# o2-div-const: division by a constant without a divide

**Status:** open · **Fix complexity:** L · **Depends on:** none · **Board:** required
**Plan:** [3. Idioms](../plans/o2_size_and_speed_levers.md#3-idioms)
**Hidden tests:** 0 files

## Goal

`x / 10` and `x % 7` use `sdiv`/`udiv`; gcc multiplies by the inverse. This is for speed only: the code gets larger.

## Steps

1. First decide on the board whether it is worth it: cycles of `sdiv`, `udiv` and of the sequences below on the RP2350, for small and
   large operands. `sdiv` is 2 to 12 cycles. Write the numbers into the plan, and close this task if there is no gain.
2. Signed `x / 2^n` and `x % 2^n` in `source/opt/ssa/scalar/strength.c`, next to `sr_udiv`.
3. The multiplier for other divisors, unsigned and signed, with the 33-bit case. One function for computing it, with a unit test of its
   own.
4. Not at `-Os`.

## Done when

- `test_o2_targets.py -k o2-div-const-`: `sdiv10`, `udiv10`, `umod7`, `sdiv8` and `smod8` (today all use `sdiv` or `udiv`).
- Board: fewer cycles than today, for each kind that is kept.
- `-Os` objects do not change.
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_div_const.c](../../tests/ir_tests/o2_div_const.c) in `test_qemu.py`, at all levels. Passes today and must go on passing.
  Mistakes 1 to 5 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-div-const` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- 64-bit division.
- Divisors known only at run time.

## Notes

- The guard divides by 57 constants, at the values where a multiplier that is off by one shows first, and compares with a divide the
  compiler cannot fold.
