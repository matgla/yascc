# lifetime-oracle-borrows: the lifetime oracle covers `takes` and results that borrow

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/formal_checks.md)
**Hidden tests:** 0 files

## Goal

`borrow_core.py` compares `-Wlifetime` with an exact model for nullness, borrows, `out` and `inout`. Parameters that `takes` and functions
whose result borrows from an argument are not in it.

## Steps

1. Add both to the grammar and the model of `tests/formal/borrow_core.py`.
2. Run all programs up to the size the file uses now; each difference is a bug report or a mistake of the model.

## Done when

- Both are in the run of `test_ir_checks.py`, with no unexplained difference.

## Visible tests

- The programs the oracle makes.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
