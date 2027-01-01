# int128-arithmetic: arithmetic on `__int128`

**Status:** open · **Fix complexity:** M · **Depends on:** int128-type · **Board:** no
**Plan:** [step 6](../plans/arm64/06_int128.md)
**Hidden tests:** 0 files

## Goal

Addition, logic and comparisons are two 64-bit operations; multiplication, division and variable shifts call helpers.

## Steps

1. Lower the simple operations in `int128.c` of the frontend.
2. `lib/int128.c` with `__multi3`, `__divti3`, `__udivti3`, `__modti3`, `__umodti3` and the shifts; compare with libgcc on random
   operands.
3. Conversions from and to `float`, `double` and the x87 type.
4. Overflow and bit builtins, `__builtin_bswap128`.

## Done when

- The helpers give libgcc's bits on a million random pairs and on all pairs of limits.
- The ARM corpus is identical; the x86_64 gate is at its baseline or better.

## Visible tests

- The comparison with libgcc, written first.

## Hidden tests

- None.

## Not in this task

- Speed.
