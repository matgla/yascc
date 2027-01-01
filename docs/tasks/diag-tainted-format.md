# diag-tainted-format: `-Wtainted-format` follows three more ways data travels

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the open items](../static_analysis_todo.md)
**Hidden tests:** 0 files

## Goal

Not followed: memory behind a pointer of unknown origin, a large struct copied by a helper call, and a write through a parameter after the
seventh.

## Steps

1. A test per case, with a harmless twin that must stay quiet.
2. `source/ir/taint.c`: treat the copy helpers as copies, and give the summary a list instead of seven bits.
3. Unknown pointers last: warn only if the same function stored tainted data through the same pointer.

## Done when

- The three cases are reported and their twins are not.
- `make test` passes; a file that compiled before still compiles, unless the goal says otherwise.

## Visible tests

- The cases, written first, as strict xfails.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
