# o2-nested-select: `a > b ? (a > c ? a : c) : (b > c ? b : c)` has no branches

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [3. Idioms](../plans/o2_size_and_speed_levers.md#3-idioms)
**Hidden tests:** 0 files

## Goal

A nested `?:` keeps the outer branch and a join. gcc turns it into two compares with an IT block each.

## Steps

1. `source/opt/late/cfg/if_convert.c`: after the inner diamonds are converted, try the outer one again, if its arms hold only selects and
   moves.
2. Each arm may compute only what has no side effects and cannot trap. A load is neither.

## Done when

- `test_o2_targets.py -k o2-nested-select-`: `max3` (today: two branches).
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_select.c](../../tests/ir_tests/o2_select.c) in `test_qemu.py`, at all levels. Passes today and must go on passing. Mistakes
  5, 6 and 7 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-nested-select` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- `max`/`min` as an IR operation.
