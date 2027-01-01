# a64-quality: `-O2` is within 1.2 times gcc's

**Status:** open · **Fix complexity:** L · **Depends on:** a64-gen-optimized, a64-link · **Board:** no
**Plan:** [step 8](../plans/arm64/08_code_quality.md)
**Hidden tests:** 0 files

## Goal

Measured as the table for x86_64, on the Pi.

## Steps

1. The first row: everything in its slot.
2. Then in the order of the plan: registers, fused operands, pairs, `csel` and `ccmp`, `adrp` once per page, post-index, unrolling.
3. A row in the table for each.

## Done when

- The geometric mean over `tests/benchmarks` is below 1.2.
- The aarch64 baseline loses nothing.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The gate; the programs each task names.

## Hidden tests

- None.

## Not in this task

- NEON.
