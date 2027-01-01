# a64-neon: loops use NEON

**Status:** open · **Fix complexity:** L · **Depends on:** a64-vector-split, a64-quality, a64-inline-asm · **Board:** no
**Plan:** [step 8](../plans/arm64/08_code_quality.md)
**Hidden tests:** 0 files

## Goal

The same loops as on x86_64, with an instruction set that has what SSE2 lacks.

## Steps

1. The code for NEON behind the interface of `a64-vector-split`.
2. The sum idiom and `__tcc_strlen`.

## Done when

- `929` to `937` pass on the Pi, and the array benchmarks are faster than without it.
- The aarch64 baseline loses nothing.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The gate; the programs each task names.

## Hidden tests

- None.

## Not in this task

- Loops x86_64 does not take.
