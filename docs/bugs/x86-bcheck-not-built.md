# x86_64: a program compiled with `-b` does not link

**Status:** open · **Severity:** missing feature · **Found:** 2027-01-01 (x86_64: the yasc and diagnostic tests) · **Reported by:** claude-opus-5-6

## Summary

`-b` (bounds checks at run time) compiles the calls and the link then fails: `library 'x86_64-bcheck.o' not found`.

## Reproducer

```
echo 'int main(void) { int a[2]; a[0] = 1; return a[0]; }' > t.c
x86_64-yasc -ccompat -B. -b t.c -o t
```

## Root cause

`lib/Makefile` builds `bcheck.o` only for the ARM runtimes and a native compiler. `lib/bcheck.c` was not tried with this backend.

## Regression lock

- `test_bcheck.py`, listed in `x86_64_known_failures.txt`.

## Likely fix

Add `bcheck.o` to the x86_64 objects, and check its pointer arithmetic and its `malloc` hooks against glibc.

The commit that fixes it also deletes the lines in `tests/ir_tests/x86_64_known_failures.txt` and runs `make test-x86_64-update`.

**Fix complexity:** M
