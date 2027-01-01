# x86-yasc-pytests: the yasc and diagnostic tests run with any target's compiler

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/x86_64_target.md)
**Hidden tests:** 0 files

## Goal

Test files name `armv8m-yasc` by path, many with ARM flags. They test the shared frontend, and no other target runs them. The arm64 plan
needs the same.

## Steps

1. The compiler and its flags come from `tcc_target.py`. Together with the bug
   [qemu-tests-ignore-compiler-option](../bugs/qemu-tests-ignore-compiler-option.md), which has the same cause.
2. Module tests build their `.ymi` with the compiler under test, as it records the ABI.
3. Tests about ARM code are marked and skipped elsewhere.

## Done when

- `pytest --target=x86_64` runs the yasc files; what fails has a report.
- Only tests about ARM code contain `armv8m-yasc`.
- `make test-x86_64` is at its baseline or better; the ARM corpus is identical.

## Visible tests

- The files themselves.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
