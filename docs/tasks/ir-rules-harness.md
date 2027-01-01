# ir-rules-harness: the local rules are C functions that a test runs on all small values

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/formal_checks.md)
**Hidden tests:** 0 files

## Goal

The proofs are about a Python copy of the C code; a mistake in copying is not seen. As `sv_shift_range` already is, the rules should be
small pure C functions.

## Steps

1. Take the rules of `fold.c`, `strength.c` and `narrow.c` out as functions of constants, widths and flags.
2. A host program includes them and runs every value at 4 to 6 bits; run it with the unit tests.
3. For each precondition a control: without it the harness must find a counterexample.

## Done when

- The harness covers every rule of the three files and runs in under a minute.
- The corpus is identical.

## Visible tests

- The harness with its controls.

## Hidden tests

- None.

## Not in this task

- Rules about memory.
