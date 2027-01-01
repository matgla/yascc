# diag-stray-brace: an error says the same at every -O level

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the open items](../static_analysis_todo.md)
**Hidden tests:** 0 files

## Goal

At `-O1` and above a function body is saved as tokens and parsed later. A stray `{` or `}` moves its end, a body parsed at the end of the
unit sees names declared after it, and after an error `out = 1;` in yasc reads differently.

## Steps

1. A test that compiles a list of broken files at `-O0` and `-O2` and compares the messages. One stray `}` in a small function already
   gives the same at both levels; find the cases that differ first.
2. Record with a saved body the last symbol it may see, and ignore later ones.
3. Find the end of a body by the same rule as the parser at `-O0`.

## Done when

- The messages of the list are the same at `-O0`, `-O1`, `-O2` and `-Os`.
- `make test` passes; a file that compiled before still compiles, unless the goal says otherwise.

## Visible tests

- The comparison in `tests/frontend`, written first.

## Hidden tests

- None.

## Not in this task

- Better recovery at `-O0`.
