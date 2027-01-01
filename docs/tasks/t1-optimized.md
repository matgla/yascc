# t1-optimized: the optimized levels work without T32

**Status:** open · **Fix complexity:** L · **Depends on:** t1-calls-branches · **Board:** no
**Plan:** [the plan](../plans/thumb1_baseline_target.md)
**Hidden tests:** 0 files

## Goal

The passes before the backend make operations that only T32 has: shifted operands, `mla`, `ubfx`, `umull`.

## Steps

1. Each fusion asks the target whether it has the instruction.
2. `-O1`, then `-O2` and `-Os`; then libtcc1 and the soft-float helpers built for both.

## Done when

- The gate passes at all levels.
- Code for ARMv8-M Mainline is identical over the corpus.

## Visible tests

- The gate.

## Hidden tests

- None.

## Not in this task

- Speed against gcc.
