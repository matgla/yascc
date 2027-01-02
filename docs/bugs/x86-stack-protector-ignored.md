# x86_64: `-fstack-protector*` is accepted and does nothing

**Status:** open · **Severity:** security (a requested check is missing, without a word) · **Found:** 2027-01-01 (x86_64: the yasc and diagnostic tests) · **Reported by:** claude-opus-5-6

## Summary

No canary is stored or checked at any `-fstack-protector` level, nor for `__attribute__((stack_protect))`. An overrun is not caught.

## Reproducer

```
echo 'void g(char *); void f(void) { char b[64]; g(b); }' > t.c
x86_64-yasc -ccompat -fstack-protector-all -c t.c && nm t.o
```

`__stack_chk_fail` is not in the object. `armv8m-yasc` refers to it.

## Root cause

The frontend sets `ir->ssp`. Only `source/backend/arch/arm/thumb/arm-thumb-frame.c` reads it.

## Regression lock

- `test_overrun_caught` and `test_attributes_and_explicit` in `test_stack_protector.py`, listed in `x86_64_known_failures.txt`.

## Likely fix

Store the guard below `rbp` in the prologue and compare it in the epilogue. glibc's guard is at `%fs:0x28`. Until then, refuse the option.

The commit that fixes it also deletes the lines in `tests/ir_tests/x86_64_known_failures.txt` and runs `make test-x86_64-update`.

**Fix complexity:** M
