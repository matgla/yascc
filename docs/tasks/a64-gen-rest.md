# a64-gen-rest: switches, computed goto, VLA, tail calls, atomics and builtins

**Status:** open · **Fix complexity:** M · **Depends on:** a64-gen-fp · **Board:** no
**Plan:** [step 3](../plans/arm64/03_a64_codegen.md)
**Hidden tests:** 0 files

## Goal

The operations that are left at `-O0`.

## Steps

1. Switch tables with 32-bit offsets; `br`; VLA.
2. Atomics with LSE; loops with `ldxr`/`stxr` for plain armv8-a.
3. The bit builtins, `__builtin_trap`, prefetch, return address.

## Done when

- Every program that is not excluded passes at `-O0` under QEMU and on the Pi, and the torture tests that need no struct arguments or
  varargs.
- The aarch64 baseline grows and loses nothing.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The gate; the programs each task names.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
