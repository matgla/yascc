# x86_64: arithmetic on `_Complex long` gives `_Complex long long`

**Status:** open · **Severity:** correctness (wrong type) · **Found:** 2027-01-01 (sorting the accepted failures of the x86_64 gate) · **Reported by:** claude-opus-5-6

## Summary

`a + b`, `a - b`, `a * b` and `a / b` of `_Complex long` have type `_Complex long long`. The values are right.

## Reproducer

```c
#include <stdio.h>
#define C(e) _Generic((e), _Complex long: "_Complex long", _Complex long long: "_Complex long long")
int main(int argc, char **argv) { _Complex long a = argc; printf("%s\n", C(a + a)); return 0; }
```

Prints `_Complex long long` at all levels.

## Root cause

`source/frontend/gen/op/complex.c:574`, `gen_complex_int_arith`: `elem_long` keeps `VT_LONG` only when the base type is `VT_INT`, which is
`long` on a 32-bit target. On x86_64 `long` is `VT_LLONG | VT_LONG`.

## Regression lock

- `bug_complex_long_arith_type` in `tests/ir_tests/test_qemu.py`, listed in `x86_64_known_failures.txt`.

## Likely fix

Take `VT_LONG` from `comb_elem.t` for both base types.

The commit that fixes it also deletes the line in `tests/ir_tests/x86_64_known_failures.txt` and runs `make test-x86_64-update`.

**Fix complexity:** S
