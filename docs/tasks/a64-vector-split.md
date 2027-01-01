# a64-vector-split: the vectorizer's analysis does not know the target

**Status:** open · **Fix complexity:** M · **Depends on:** a64-props-opt · **Board:** no
**Plan:** [step 8](../plans/arm64/08_code_quality.md)
**Hidden tests:** 0 files

## Goal

`x86_64-vectorize.c` holds the analysis of the loop and the SSE2 code in one file.

## Steps

1. The analysis, the checks for overlap and the call protocol go to `source/opt/ssa/loop/` (the plan still says `flat/loop`).
2. The code behind an interface: widths, operations, registers.

## Done when

- The x86_64 output is identical.
- The aarch64 baseline loses nothing.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- `929` to `937` of the vectorizer tests.
- The gate; the programs each task names.

## Hidden tests

- None.

## Not in this task

- NEON.
