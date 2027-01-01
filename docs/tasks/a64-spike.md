# a64-spike: `aarch64-yasc` builds and parses, with a backend that only names what is missing

**Status:** open · **Fix complexity:** M · **Depends on:** a64-props-rest · **Board:** no
**Plan:** [step 1](../plans/arm64/01_spike.md)
**Hidden tests:** 0 files

## Goal

It shows early what of 64-bit ARM the frontend does not know: unsigned `char`, the 128-bit `long double`, the ABI.

## Steps

1. A sysroot from the Pi, and `AARCH64_SYSROOT`.
2. The files of `source/backend/arch/arm64/`, every hook stops with its name.
3. Predefines compared with the Pi's gcc.
4. Count over `tests/ir_tests`: what parses, and which hook each file reaches first.

## Done when

- `make aarch64-yasc` works with `UNITY=no` and `UNITY=yes`.
- The three counts are in the step's file.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- None; the counts are the result.

## Hidden tests

- None.

## Not in this task

- Generating code.
