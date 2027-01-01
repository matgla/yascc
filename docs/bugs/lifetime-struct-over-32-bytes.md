# `-Wlifetime` does not follow the members of a local struct over 32 bytes

**Status:** open · **Severity:** diagnostics (a leak is not reported) · **Found:** 2027-01-01 (the yasc tests on x86_64) · **Reported by:** claude-opus-5-6

## Summary

An `owned` member of an initialised local struct is followed when the struct has up to 32 bytes. Above that nothing is said. All targets;
a struct with pointers reaches the size sooner on x86_64.

## Reproducer

```c
#include <stdlib.h>
typedef struct { int *owned f; int k; } S;
typedef struct { int n; S arr[4]; } W; /* 36 bytes on ARM; arr[3] is reported */
void a(void) { W wl = {.n = 0}; wl.arr[0].f = malloc(4); wl.arr[0].f = malloc(3); free(wl.arr[0].f); }
```

Compiled as yasc with `armv8m-yasc -Wlifetime`: the overwritten pointer is not reported.

## Root cause

Measured with structs of 12 to 248 bytes on both targets; the code was not traced. 32 bytes is also where the initializer becomes a call
that clears the object.

## Regression lock

- `test_reported[local_arr_member-*]` in `test_yasc_lifetime_shapes.py` (28 bytes on ARM, 56 on x86_64), listed in `x86_64_known_failures.txt`.

## Likely fix

Take the call that clears a whole local as its initialisation. Then give the test a second struct over 32 bytes for ARM.

The commit that fixes it also deletes the lines in `tests/ir_tests/x86_64_known_failures.txt` and runs `make test-x86_64-update`.

**Fix complexity:** S
