# x86_64: `-fsyntax-only` stops at the interface files the ARM compiler wrote into `include/`

**Status:** open · **Severity:** usability (only in a tree that builds both compilers) · **Found:** 2027-01-01 (x86_64: the yasc and diagnostic tests) · **Reported by:** claude-opus-5-6

## Summary

`include/stddef.ymi` is written by the compiler that builds it first. The x86_64 compiler writes its own when it compiles, but `-fsyntax-only`
may not write one and stops.

## Reproducer

```
printf '#include <stdlib.h>\n' > t.c          # yasc, after `make cross`
x86_64-yasc -B. -Iinclude -fsyntax-only t.c
```

`'include/stddef.ymi' was built by another compiler or for another ABI (...)`.

## Root cause

One interface file for all targets. `yasc_build_allowed` in `source/frontend/gen/decl/module.c` forbids building one under `-fsyntax-only`.

## Regression lock

- `test_max_errors[-fsyntax-only]` in `test_diag_format.py`, listed in `x86_64_known_failures.txt`.

## Likely fix

A directory per target for the interfaces of `include/`, or under `-fsyntax-only` read the module's source and write nothing.

The commit that fixes it also deletes the lines in `tests/ir_tests/x86_64_known_failures.txt` and runs `make test-x86_64-update`.

**Fix complexity:** M
