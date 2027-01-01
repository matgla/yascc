# diag-void-inline-dropped: a dropped call of a void `static inline` does not hide its warnings

**Status:** open · **Fix complexity:** S · **Depends on:** none · **Board:** no
**Plan:** [the open items](../static_analysis_todo.md)
**Hidden tests:** 0 files

## Goal

With `-ccompat` and without `-Wall`, a void `static inline` whose every call is dropped before its body is parsed reports nothing at `-O1`
and above.

## Steps

1. Write the case as a test at `-O0` and `-O1`.
2. Parse such a body once for its diagnostics, or keep the call until it is parsed. Measure the compile time of `zig.c`, which has
   thousands of them.

## Done when

- The same warnings at `-O0` and `-O1`.
- Compile time of `zig.c` is within 1%.
- `make test` passes; a file that compiled before still compiles, unless the goal says otherwise.

## Visible tests

- The case, in `tests/frontend`.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
