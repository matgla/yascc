# x86_64: `__builtin_bswap32` of a comparison swaps the left operand of the comparison

**Status:** open · **Severity:** correctness (miscompile) · **Found:** 2027-01-01 (sorting the accepted failures of the x86_64 gate) · **Reported by:** claude-opus-5-6

## Summary

The argument `a < b` of `__builtin_bswap32` is not turned into 0 or 1. The result is the byte swap of `a`. All levels; `@bswap` in yasc too.
`__builtin_bswap16` and `__builtin_bswap64` are right.

## Reproducer

```c
#include <stdio.h>
__attribute__((noinline)) unsigned lt(int a, int b) { return __builtin_bswap32(a < b); }
int main(void) { printf("%x %x\n", lt(1, 2), lt(2, 1)); return 0; }
```

Prints `1000000 2000000`. Expected: `1000000 0`.

## Root cause

`source/frontend/gen/builtin/fp2.c`, `gen_bswap`: in the code, `cmp` is followed by a move of `a` into `rdi` and the call of the helper.
The pending comparison (`VT_CMP`) is not materialized before the libcall takes its operand. Not traced further.

## Regression lock

- `1043_builtins_bswap_expect_cimag_nan` in `tests/ir_tests/test_qemu.py`, listed in `x86_64_known_failures.txt`.
- `1049_yasc_catch_dead_and_bswap` in `tests/ir_tests/test_qemu.py`, listed in `x86_64_known_failures.txt`.

## Likely fix

Materialize the operand before the 32-bit libcall, as the other sizes do. Check the other users of `gen_builtin_libcall` for the same.

The commit that fixes it also deletes the line in `tests/ir_tests/x86_64_known_failures.txt` and runs `make test-x86_64-update`.

**Fix complexity:** S
