# o2-mul64-moves: a 64-bit multiplication does not copy its operands

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [2. 64-bit integers](../plans/o2_size_and_speed_levers.md#2-64-bit-integers)
**Hidden tests:** 0 files

## Goal

`a * b` takes 13 instructions and three callee-saved registers; gcc needs 5 and none. Seven of ours are `mov`.

## Steps

1. `thumb_emit_mul64_mop` in `arm-thumb-alu.c` starts with `umull` into the destination, which is why the destination may not share a
   register with a source.
2. Do the cross products first: `mul t, a_hi, b_lo; mla t, a_lo, b_hi, t; umull lo, hi, a_lo, b_lo; add hi, t`. After that `umull` reads
   only the low words, and the destination may be the sources' registers.
3. Then let the allocator use that: find what keeps the operands and the result of this instruction apart.

## Done when

- `test_o2_targets.py -k o2-mul64-moves-`: `mul` (today 13 instructions, wanted at most 7, and no push).
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_int64_ops.c](../../tests/ir_tests/o2_int64_ops.c) in `test_qemu.py`, at all levels. Passes today and must go on passing.
  Mistakes 6, 7 and 8 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-mul64-moves` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- Soft doubles: coalescing them was measured and rejected, see the plan.
- `umull` of two 32-bit values.
