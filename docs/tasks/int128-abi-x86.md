# int128-abi-x86: `__int128` is passed as gcc passes it on x86_64

**Status:** open · **Fix complexity:** M · **Depends on:** int128-arithmetic · **Board:** no
**Plan:** [step 6](../plans/arm64/06_int128.md)
**Hidden tests:** 0 files

## Goal

Arguments, results, structs and varargs have to match, or objects of both compilers cannot be linked.

## Steps

1. The classes in the SysV part: two integer registers, 16-aligned on the stack.
2. `lib/va_list.c`.
3. Take the 11 skips out of `tests/gcctestsuite/conftest.py` for x86_64.
4. `-fsyntax-only` over all glibc headers: `scripts/header_sweep.py` (new; arm64 uses it again).

## Done when

- `test_x86_64_abi.py` passes with `__int128` in both directions at `-O0` to `-O2`.
- The torture tests with `__int128` are in the baseline.
- The ARM corpus is identical; the x86_64 gate is at its baseline or better.

## Visible tests

- The ABI cases, written first.

## Hidden tests

- None.

## Not in this task

- aarch64.
