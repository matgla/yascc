# x86_64: the IR interpreter checks no function

**Status:** open · **Severity:** test infrastructure (passes are not checked) · **Found:** 2027-01-01 (x86_64: the yasc and diagnostic tests) · **Reported by:** claude-opus-5-6

## Summary

`TCC_IR_EXEC` runs each function's IR before and after every pass and names the pass that changes its result. On x86_64 it reports 0
functions, so a pass that breaks 64-bit code is found only by running a program.

## Reproducer

```
echo 'int f(int x) { return x * 3 + 1; }' > t.c
TCC_IR_EXEC=4 TCC_IR_EXEC_VERBOSE=1 x86_64-yasc -ccompat -O2 -c t.c
```

Prints `irexec: total: 0 functions, ...`.

## Root cause

`source/ir/irexec.c`, `tcc_ir_exec_begin` returns when `PTR_SIZE != 4`. The interpreter's memory has 32-bit addresses.

## Regression lock

- `test_ir_checks.py` (the tests that need a result), listed in `x86_64_known_failures.txt`.
- `test_checks_run_on_loaded_ir` in `test_tir.py`, listed in `x86_64_known_failures.txt`.

## Likely fix

64-bit addresses in the interpreter's memory and in the values of pointer operands; the calls' argument layout of the SysV ABI.

The commit that fixes it also deletes the lines in `tests/ir_tests/x86_64_known_failures.txt` and runs `make test-x86_64-update`.

**Fix complexity:** L
