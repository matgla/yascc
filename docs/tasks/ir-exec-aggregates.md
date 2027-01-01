# ir-exec-aggregates: the IR interpreter runs stores of whole structs

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/formal_checks.md)
**Hidden tests:** 0 files

## Goal

Functions with aggregate stores are "unsupported", one of the largest groups. No pass is checked on them, and struct copies are where many
bugs were.

## Steps

1. Count the groups today with `ir_check.py --summary` and write the numbers here.
2. In `source/ir/irexec.c`: BLOCK_COPY and struct stores byte by byte, with the undefined bit of each byte.

## Done when

- Aggregate stores are no reason for "unsupported" any more over `tests/ir_tests` at `-O2`.
- A deliberate mistake in `copy_fwd` is reported.

## Visible tests

- A program for each form in `test_ir_checks.py`.

## Hidden tests

- None.

## Not in this task

- Complex numbers, VLA, asm.
