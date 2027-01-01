# o2-sat-clamp: a clamp to a power of two becomes `usat` or `ssat`

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [3. Idioms](../plans/o2_size_and_speed_levers.md#3-idioms)
**Hidden tests:** 0 files

## Goal

Clamping to 0..255 or -128..127 is two compares and two branches today and one instruction in gcc.

## Steps

1. Match the two selects or diamonds on one value, in both orders, where `if_convert` sees them (`source/opt/late/cfg/if_convert.c`).
2. Only for 0..2^n-1 (`usat`) and -2^n..2^n-1 (`ssat`), signed operands, and lower bound below upper bound.
3. A new IR operation needs its entry in every table that lists operations: both back ends, the dump and `optflag-check`.

## Done when

- `test_o2_targets.py -k o2-sat-clamp-`: `unsigned8` and `signed8` (today no `usat`/`ssat`).
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_select.c](../../tests/ir_tests/o2_select.c) in `test_qemu.py`, at all levels. Passes today and must go on passing. Mistakes
  1 to 4 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-sat-clamp` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- Clamps to other bounds.
- The saturating arithmetic builtins.
