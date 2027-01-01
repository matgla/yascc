# int128-aarch64: `__int128` on aarch64

**Status:** open · **Fix complexity:** M · **Depends on:** int128-abi-x86, a64-abi-composites, a64-quad-compiler · **Board:** no
**Plan:** [step 6](../plans/arm64/06_int128.md)
**Hidden tests:** 0 files

## Goal

The type and the helpers exist then. The ABI differs: a pair starts at an even register.

## Steps

1. The even-register rule, `umulh`, `adds`/`adc`.
2. Conversions from and to the 128-bit `long double`.

## Done when

- `test_aarch64_abi.py` passes with `__int128` in both directions.
- The ARM corpus is identical; the x86_64 gate is at its baseline or better.

## Visible tests

- The ABI cases, written first.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
