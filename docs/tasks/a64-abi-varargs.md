# a64-abi-varargs: variable arguments

**Status:** open · **Fix complexity:** M · **Depends on:** a64-abi-composites · **Board:** no
**Plan:** [step 4](../plans/arm64/04_aapcs64_abi.md)
**Hidden tests:** 0 files

## Goal

`va_list` has five fields on Linux, and `va_arg` looks in two register areas.

## Steps

1. `va_list` in `stdarg.h`, `va_start`, `__va_arg` in `lib/va_list.c`, `va_copy`.

## Done when

- The cases with varargs pass in both directions; `printf` of glibc prints every type.
- The aarch64 baseline grows and loses nothing.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The gate; the programs each task names.

## Hidden tests

- None.

## Not in this task

- macOS; its rules differ.
