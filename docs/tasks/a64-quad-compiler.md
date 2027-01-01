# a64-quad-compiler: `long double` on Linux aarch64

**Status:** open · **Fix complexity:** L · **Depends on:** a64-quad-softfloat, a64-abi-varargs, a64-runtime · **Board:** no
**Plan:** [step 7](../plans/arm64/07_long_double_binary128.md)
**Hidden tests:** 0 files

## Goal

The type is kept in memory as on x86_64, and each operation is a call as on ARM.

## Steps

1. Type, predefines, constants and folding.
2. Operations as calls with q0 and q1; negation and `fabsl` in place.
3. The ABI: scalar, equal floats, varargs, complex.

## Done when

- The ABI test and the torture tests with `long double` pass on the Pi.
- `printf("%Lf")`, `strtold` and `sqrtl` of glibc agree with gcc's.
- The aarch64 baseline loses nothing.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The gate; the programs each task names.

## Hidden tests

- None.

## Not in this task

- macOS, where it is `double`.
