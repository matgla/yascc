# o2-switch-int64: a `long long` switch whose cases fit in 32 bits uses a table

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [1. Switch lowering](../plans/o2_size_and_speed_levers.md#1-switch-lowering)
**Hidden tests:** 0 files

## Goal

Any 64-bit switch is a chain of 64-bit compares today: 36 instructions for six cases, 14 in gcc.

## Steps

1. `source/frontend/gen/stmt/switch.c`: accept `VT_LLONG` when all cases fit in the 32-bit type of the same signedness.
2. Before the dispatch, go to the default unless the high word is the extension of the low one: `hi == lo >> 31` when signed, `hi == 0`
   when unsigned. Then dispatch on the low word.
3. The operand may have side effects or be volatile: it is read once.

## Done when

- `test_o2_targets.py -k o2-switch-int64-`: `calls` (today: no table).
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_switch_cases.c](../../tests/ir_tests/o2_switch_cases.c) in `test_qemu.py`, at all levels. Passes today and must go on
  passing. Mistakes 15 and 16 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-switch-int64` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- Cases that do not fit in 32 bits; they keep the compares.
