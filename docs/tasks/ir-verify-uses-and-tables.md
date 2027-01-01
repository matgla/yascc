# ir-verify-uses-and-tables: the verifier checks use counts and side tables

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/formal_checks.md)
**Hidden tests:** 0 files

## Goal

`source/ir/irverify.c` checks definitions, phis and types. A use count that is too low lets DCE delete live code, and a barrel shift
recorded for a dead instruction applies to whatever takes its place; neither is checked.

## Steps

1. Recount the uses from the instructions and compare with the SSA info.
2. Check that every entry of the barrel shift table and of `orig_index` names a live instruction of the right kind.
3. For each check make a deliberate mistake in a debug build and see it reported.

## Done when

- Both checks run under `--verify`, and `ir_check.py` over `tests/ir_tests` reports nothing.
- A unit test per check with broken IR.

## Visible tests

- The unit tests, written first.

## Hidden tests

- None.

## Not in this task

- Checks after register allocation.
