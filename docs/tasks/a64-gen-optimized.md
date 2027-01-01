# a64-gen-optimized: the optimized levels

**Status:** open · **Fix complexity:** M · **Depends on:** a64-gen-rest · **Board:** no
**Plan:** [step 3](../plans/arm64/03_a64_codegen.md)
**Hidden tests:** 0 files

## Goal

The optimizer asks the backend what it can do. Each answer is turned on with a test.

## Steps

1. `-O1`, then `-O2` and `-Os`.
2. Answers that differ from ARM: no predication, other immediates.

## Done when

- The gate passes at all levels, and the torture tests at `-O0` to `-O2`, less those that need the full ABI.
- The aarch64 baseline grows and loses nothing.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The gate; the programs each task names.

## Hidden tests

- None.

## Not in this task

- Speed.
