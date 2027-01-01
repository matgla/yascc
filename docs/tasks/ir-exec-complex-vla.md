# ir-exec-complex-vla: the IR interpreter runs complex numbers and VLAs

**Status:** open · **Fix complexity:** M · **Depends on:** ir-exec-aggregates · **Board:** no
**Plan:** [the plan](../plans/formal_checks.md)
**Hidden tests:** 0 files

## Goal

These two are the next groups of "unsupported" functions.

## Steps

1. Complex values: pairs in registers and in memory, and the helper calls for `*` and `/`.
2. VLA: a stack pointer in the interpreter, with save, restore and the alignment of each allocation.

## Done when

- Neither is a reason for "unsupported" over `tests/ir_tests` at `-O2`.

## Visible tests

- A program for each in `test_ir_checks.py`.

## Hidden tests

- None.

## Not in this task

- `long double` on x86_64.
