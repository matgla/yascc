# o2-cmp64-scratch: a 64-bit compare does not save a register for its scratch

**Status:** open · **Fix complexity:** S · **Depends on:** none · **Board:** no
**Plan:** [2. 64-bit integers](../plans/o2_size_and_speed_levers.md#2-64-bit-integers)
**Hidden tests:** 0 files

## Goal

`a < b` is wrapped in `push {r0}` and `pop {r0}`, because `sbcs` needs somewhere to write a result nobody reads.

## Steps

1. `source/backend/arch/arm/thumb/arm-thumb-alu.c`, the high half of a `CMP` (next to "For CMP, the high-word SBCS must set flags"): find
   out why the scratch allocator returns a pushed r0 in a leaf function instead of r12.
2. Prefer r12, then a source register whose last use is this compare.

## Done when

- `test_o2_targets.py -k o2-cmp64-scratch-`: `lt` (today 8 instructions with a push, wanted at most 6 without).
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_int64_ops.c](../../tests/ir_tests/o2_int64_ops.c) in `test_qemu.py`, at all levels. Passes today and must go on passing.
  Mistakes 1, 2 and 3 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-cmp64-scratch` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- Compares for equality; they do not use `sbcs`.

## Notes

- Mistake 3 is the one to fear: the scratch is a register that is still read.
