# x86_64: `-fstack-usage` and the frame size warnings abort the compiler

**Status:** open · **Severity:** robustness (abort) · **Found:** 2027-01-01 (x86_64: the yasc and diagnostic tests) · **Reported by:** claude-opus-5-6

## Summary

`-fstack-usage`, `-Wframe-larger-than=`, `-Wstack-usage=` and `-fcallgraph-info` stop with `backend hook not implemented:
tcc_gen_machine_stack_begin` and SIGABRT.

## Reproducer

```
echo 'int f(int x) { char b[64]; b[x] = 1; return b[0]; }' > t.c
x86_64-yasc -ccompat -fstack-usage -c t.c
```

## Root cause

`source/backend/arch/x86_64/x86_64-stubs.c` has stubs for the hooks that count a frame's bytes; `gen_function_body` calls them when one
of the options is given. The call graph also reads the call sites from ARM relocations.

## Regression lock

- `test_stack_usage.py`, listed in `x86_64_known_failures.txt`.
- `test_stack_budget_*` in `test_checks_examples.py`, listed in `x86_64_known_failures.txt`.

## Likely fix

Implement the hooks: the frame is fixed once the prologue is written. Read `R_X86_64_PLT32` and `PC32` for the call graph.

The commit that fixes it also deletes the lines in `tests/ir_tests/x86_64_known_failures.txt` and runs `make test-x86_64-update`.

**Fix complexity:** M
