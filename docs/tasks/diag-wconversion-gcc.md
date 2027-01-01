# diag-wconversion-gcc: `-Wconversion` and `-Wtautological-compare` agree with gcc

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the open items](../static_analysis_todo.md)
**Hidden tests:** 0 files

## Goal

Known differences: constants under `-Wfloat-conversion`, the type of a builtin's result, a comparison with its operands swapped, and a
comparison inside a macro, where gcc is quiet.

## Steps

1. A file with the cases of each difference, and a test that compares our lines with gcc's.
2. Fix them one by one.

## Done when

- The test has no exception left.
- `make test` passes; a file that compiled before still compiles, unless the goal says otherwise.

## Visible tests

- The comparison with gcc, written first.

## Hidden tests

- None.

## Not in this task

- Options we do not have.
