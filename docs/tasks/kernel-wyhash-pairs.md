# kernel-wyhash-pairs: the mixing loop of Wyhash does not pack its pairs again

**Status:** open · **Fix complexity:** L · **Depends on:** kernel-battery-rerun · **Board:** no
**Plan:** [the report](../plans/perf/kernel-wyhash-pair-repacking-spills.md)
**Hidden tests:** 0 files

## Goal

PACK64 and copies of register pairs stay in the 48-byte loop. Removing a narrow copy can make a wide pair live longer and cause a spill,
so each removal has to pay.

## Steps

1. Measure again: `test_wyhash_codegen.py` has the current limits.
2. Simplify pairs before allocation (`pack64.c`, `umaal_fusion`): a PACK64 of the two halves of the same value is that value.
3. Accept a change only if neither the frame nor the saved registers grow.

## Done when

- `Wyhash.update` in `zig-version` executes fewer than 101,793 instructions; the hash values are unchanged.
- The five checks at the end of the [o2 plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- `bug_wyhash_pair_spills.c` and `test_wyhash_codegen.py` pass today and go on passing.
- Written first: a program in `test_qemu.py` for the results, and a check of the disassembly in `test_codegen_asm.py` as a strict xfail
  that gcc's code already passes.

## Hidden tests

- None.

## Not in this task

- Unrolling the loop.
