# a64-abi-gnu: nested functions, non-local goto and `__builtin_apply`

**Status:** open · **Fix complexity:** M · **Depends on:** a64-abi-varargs · **Board:** no
**Plan:** [step 4](../plans/arm64/04_aapcs64_abi.md)
**Hidden tests:** 0 files

## Goal

GNU extensions that depend on registers and the frame.

## Steps

1. The static chain in x18, and trampolines.
2. The buffers of `__builtin_setjmp` and of a non-local goto.
3. The block of `__builtin_apply`; take its layout from gcc.

## Done when

- The torture tests for each pass; none is excluded for the ABI.
- The aarch64 baseline grows and loses nothing.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The gate; the programs each task names.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
