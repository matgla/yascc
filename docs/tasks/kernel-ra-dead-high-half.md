# kernel-ra-dead-high-half: a 64-bit value with a dead high half takes one register

**Status:** open · **Fix complexity:** L · **Depends on:** kernel-battery-rerun · **Board:** no
**Plan:** [the report](../plans/perf/kernel-u64-zero-high-shift.md)
**Hidden tests:** 0 files

## Goal

`zero_half64` runs after allocation and finds high words that are never written. Their registers are already reserved, so a small function
saves r4-r7 for nothing.

## Steps

1. Make the repro compile again (see `kernel-battery-rerun`).
2. Let the allocator release the register after `zero_half64` has confirmed the half, before the prologue decides what to save. Computing
   the fact before allocation is not safe; the header of the pass says why.
3. Check that no later pass adds a reader: `cmp_imm_swap`, `backedge_phi_hoist`, jump threading, coalescing.

## Done when

- `plain_expand` of the repro has no `push` (r5 and r7 are saved and not used in the report).
- The five checks at the end of the [o2 plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Written first: a program in `test_qemu.py` for the results, and a check of the disassembly in `test_codegen_asm.py` as a strict xfail
  that gcc's code already passes.

## Hidden tests

- None.

## Not in this task

- High halves that are written and not read; `shift64_dead_half` has those.
