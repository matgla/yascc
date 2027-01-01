# x86_64: a compound literal of a 16-byte vector is aligned to 8

**Status:** open · **Severity:** correctness (misaligned object) · **Found:** 2027-01-01 (sorting the accepted failures of the x86_64 gate) · **Reported by:** claude-opus-5-6

## Summary

`&(V4){1, 2, 3, 4}` of a type with `vector_size(16)` can be at an address that is not a multiple of 16. A variable of the type is right, and
so is a literal of a struct with `aligned(32)`. Seen from `-O1` on; at `-O0` the frame happens to fit.

## Reproducer

```c
#include <stdio.h>
typedef float V4 __attribute__((vector_size(16)));
__attribute__((noinline)) unsigned off(const void *p) { return (unsigned)((unsigned long)p & 15); }
__attribute__((noinline)) int f(int x) { char z[24]; z[x] = 1; return z[x] - 1 + (int)off(&(V4){1, 2, 3, 4}); }
int main(void) { printf("%d\n", f(3)); return 0; }
```

`-O1`, `-O2` and `-Os` print `8`. Expected: `0`.

## Root cause

Not traced. `source/frontend/gen/init/alloc.c` places over-aligned literals at run time; the vector literal seems to miss that path on
x86_64.

## Regression lock

- `bug_overaligned_compound_literal` in `tests/ir_tests/test_qemu.py`, listed in `x86_64_known_failures.txt`.

## Likely fix

Find which alignment `decl_initializer_alloc` sees for the vector type, and give the slot 16 bytes.

The commit that fixes it also deletes the line in `tests/ir_tests/x86_64_known_failures.txt` and runs `make test-x86_64-update`.

**Fix complexity:** S
