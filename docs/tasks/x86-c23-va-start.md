# x86-c23-va-start: `va_start(ap)` with one argument on x86_64

**Status:** open · **Fix complexity:** S · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/x86_64_target.md)
**Hidden tests:** 0 files

## Goal

C23 makes the second argument of `va_start` optional. On ARM it is, on x86_64 the compiler says `',' expected (got ")")`.

## Steps

1. `source/frontend/gen/expr/primary.c`, the SysV branch of `TOK_builtin_va_start`, calls `parse_builtin_params(0, "ee")` and drops the second
   value. Parse it as the ARM branch does: one argument, and whatever follows is read and discarded.

## Done when

- `va_start(ap)` and `va_start(ap, last)` give the same code.
- The lines that name this task are gone from `tests/ir_tests/x86_64_known_failures.txt`, and `make test-x86_64-update` has
  recorded the passes.
- `make test-x86_64` is at its baseline or better; the ARM corpus is identical.

## Visible tests

- `bug_c23_va_start_one_arg`; it fails today.

## Hidden tests

- None.

## Not in this task

- The Windows and RISC-V branches of the same case.
