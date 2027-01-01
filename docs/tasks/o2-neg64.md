# o2-neg64: `-a` on a `long long` needs no zero in a register

**Status:** open · **Fix complexity:** S · **Depends on:** none · **Board:** no
**Plan:** [2. 64-bit integers](../plans/o2_size_and_speed_levers.md#2-64-bit-integers)
**Hidden tests:** 0 files

## Goal

`0 - a` loads two zeros. `negs r0, r0; sbc.w r1, r1, r1, lsl #1` loads none.

## Steps

1. `arm-thumb-alu.c`, 64-bit `SUB` with the constant 0 on the left: emit `rsbs lo, lo, #0`, then `sbc hi, hi, hi, lsl #1`.
2. `hi - 2 * hi - borrow` is `-hi - borrow`. Check the case where the destination's low register is the source's high one.

## Done when

- `test_o2_targets.py -k o2-neg64-`: `neg` (today 5 instructions, wanted at most 3).
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_int64_ops.c](../../tests/ir_tests/o2_int64_ops.c) in `test_qemu.py`, at all levels. Passes today and must go on passing.
  Mistakes 4 and 5 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-neg64` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- `0 - a` for 32 bits; that is `negs` already.
