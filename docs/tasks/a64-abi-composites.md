# a64-abi-composites: structs as arguments and results

**Status:** open · **Fix complexity:** L · **Depends on:** a64-gen-memory-calls, a64-gen-fp, a64-abi-tests · **Board:** no
**Plan:** [step 4](../plans/arm64/04_aapcs64_abi.md)
**Hidden tests:** 0 files

## Goal

AAPCS64: one to four equal floats in FP registers, up to 16 bytes in integer registers, anything larger by reference.

## Steps

1. Share the classifier of equal floats with ARM.
2. The caller, the callee (`ir/gen/params.c`), the results (x8 for memory), the stack.
3. `_Complex float` and `double`.

## Done when

- `test_aarch64_abi.py` passes in both directions at `-O0` to `-O2`, without varargs.
- The aarch64 baseline grows and loses nothing.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The gate; the programs each task names.

## Hidden tests

- None.

## Not in this task

- Varargs.
