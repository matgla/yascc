# a64-quad-softfloat: a soft-float library for the 128-bit `long double`

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [step 7](../plans/arm64/07_long_double_binary128.md)
**Hidden tests:** 0 files

## Goal

glibc on aarch64 uses IEEE binary128. Arithmetic and constant folding share one implementation. It can be written and tested now: gcc on
x86_64 has the same type as `__float128`.

## Steps

1. `lib/softquad.c`: arithmetic, comparisons, conversions, with libgcc's names.
2. Conversion from and to decimal.

## Done when

- The same bits as libgcc's on a million random pairs and on all pairs of special values; the same strings as `strfromf128`.
- The aarch64 baseline loses nothing.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The comparison with gcc's `__float128`, written first.
- The gate; the programs each task names.

## Hidden tests

- None.

## Not in this task

- The compiler's side.
