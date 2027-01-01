# x86_64: `__builtin_ulabs` of a variable has type `unsigned long long`

**Status:** open · **Severity:** correctness (wrong type) · **Found:** 2027-01-01 (sorting the accepted failures of the x86_64 gate) · **Reported by:** claude-opus-5-6

## Summary

The result of `__builtin_ulabs(x)` must be `unsigned long`. With a constant it is, with a variable it is `unsigned long long`. The size is
the same, so only `_Generic`, `typeof` and warnings show it.

## Reproducer

```c
#include <stdio.h>
#define T(e) _Generic((e), unsigned long: "unsigned long", unsigned long long: "unsigned long long")
int main(int argc, char **argv) { long x = argc; printf("%s\n", T(__builtin_ulabs(x))); return 0; }
```

Prints `unsigned long long` at all levels.

## Root cause

`source/frontend/gen/builtin/string.c:326` and the `vtop->type.t` after the call: the 64-bit branch makes `VT_LLONG` and drops `VT_LONG`.
On x86_64 `long` is `VT_LLONG | VT_LONG`.

## Regression lock

- `1000_abs_builtin_unsigned_const_type` in `tests/ir_tests/test_qemu.py`, listed in `x86_64_known_failures.txt`.

## Likely fix

Keep `VT_LONG` of the operand's type in both places.

The commit that fixes it also deletes the line in `tests/ir_tests/x86_64_known_failures.txt` and runs `make test-x86_64-update`.

**Fix complexity:** S
