# kernel-inline-real-ops: the inliner counts only operations that stay

**Status:** open · **Fix complexity:** M · **Depends on:** kernel-battery-rerun · **Board:** no
**Plan:** [the index](../plans/perf/kernel-bottlenecks-2026-10-12.md)
**Hidden tests:** 0 files

## Goal

The limits of 24, 32 and 12 operations count struct copies, stores of the return buffer, `0xaaaaaaaa` fills, NOPs and 0/1 tails that
disappear after inlining. Small helpers stay calls because of it.

## Steps

1. In `source/backend/generators/function.c`, list for the corpus which functions sit just above a limit and what they are made of.
2. Give each operation a cost in one shared function: 0 for what folds away at a call site. Use it at all three limits.
3. Lower the limits by what the corpus says, so the same budget is spent on real work.

## Done when

- The kernel executes fewer instructions, and its `.text` does not grow by more than 0.5%.
- Compile time over the corpus is within 1%.
- The five checks at the end of the [o2 plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Written first: a program in `test_qemu.py` for the results, and a check of the disassembly in `test_codegen_asm.py` as a strict xfail
  that gcc's code already passes.

## Hidden tests

- None.

## Not in this task

- Deciding from the call site; `kernel-inline-bottom-up`.
