# kernel-loop-invariants: a loop does not reload or test again what cannot change

**Status:** open · **Fix complexity:** M · **Depends on:** kernel-battery-rerun · **Board:** no
**Plan:** [the report](../plans/perf/kernel-validate-reused-copy-local-roundtrip.md)
**Hidden tests:** 0 files

## Goal

In `names_end` the test `lookup != null` and two loads of the same field run in every turn; in `validate` `h->const_rodata_length` is
loaded in every turn (`ldr r5, [r0, #124]` in the repro), although nothing in the loop writes memory.

## Steps

1. The load first: it is behind a condition in the loop, so LICM does not hoist it. It is safe when the same object is read on every path
   before the loop, which the repro does (`[r0, #120]`).
2. Then the test: unswitch a loop on a condition that does not change, when the body is small. Not at `-Os`.

## Done when

- The loop of `validate_data_relocs` reads `h` no more.
- The five checks at the end of the [o2 plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Written first: a program in `test_qemu.py` for the results, and a check of the disassembly in `test_codegen_asm.py` as a strict xfail
  that gcc's code already passes.

## Hidden tests

- None.

## Not in this task

- Loads that could trap.
