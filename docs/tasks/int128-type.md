# int128-type: `__int128` is a type on x86_64

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [step 6](../plans/arm64/06_int128.md)
**Hidden tests:** 0 files

## Goal

Today `__uint128_t` is an alias of another type, and code with `__int128` does not compile. This is the frontend's part: the type, its
conversions and its place in memory.

## Steps

1. `VT_QLONG` as `__int128`, the keywords and typedef names, size and alignment 16, `_Generic`, `__SIZEOF_INT128__`. On armv8m an error
   that says it is not supported.
2. Conversions, promotions, constants of two words.
3. Loads, stores, members, arrays, initialised globals, bit-fields.

## Done when

- A program that stores, copies and converts `__int128` prints what gcc's prints, at all levels.
- The ARM corpus is identical; the x86_64 gate is at its baseline or better.

## Visible tests

- `int128_basic.c` in `test_qemu.py`, its `.expect` made by gcc on x86_64.

## Hidden tests

- None.

## Not in this task

- Arithmetic.
