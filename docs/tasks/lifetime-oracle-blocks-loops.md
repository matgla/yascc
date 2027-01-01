# lifetime-oracle-blocks-loops: the lifetime oracle covers views of ended blocks and indexed loops

**Status:** open · **Fix complexity:** M · **Depends on:** lifetime-oracle-borrows · **Board:** no
**Plan:** [the plan](../plans/formal_checks.md)
**Hidden tests:** 0 files

## Goal

A view of a local whose block has ended, and a loop that frees or moves `a[i]`, are checked by single tests only.

## Steps

1. Add an inner block with its own objects to the grammar.
2. Add an array of owned pointers and a loop over its index.

## Done when

- Both are in the run of `test_ir_checks.py`, with no unexplained difference.

## Visible tests

- The programs the oracle makes.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
