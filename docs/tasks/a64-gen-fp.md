# a64-gen-fp: floating point

**Status:** open · **Fix complexity:** M · **Depends on:** a64-gen-memory-calls · **Board:** no
**Plan:** [step 3](../plans/arm64/03_a64_codegen.md)
**Hidden tests:** 0 files

## Goal

`float` and `double`; `long double` has tasks of its own.

## Steps

1. Arithmetic, conversions, constants from a pool, arguments in v0-v7.
2. Comparisons: the plan has the condition for each; check all against NaN.

## Done when

- `918_fp_compare_chains` passes.
- The aarch64 baseline grows and loses nothing.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The gate; the programs each task names.

## Hidden tests

- None.

## Not in this task

- `fmadd`; `-ffp-contract` is off.
