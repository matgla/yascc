# yasc-facts-dead-before-drop: stores to memory that is about to be freed are removed

**Status:** open · **Fix complexity:** M · **Depends on:** yasc-facts-subflags · **Board:** no
**Plan:** [the plan](../static_analysis_todo.md)
**Hidden tests:** 0 files

## Goal

O6. Nobody can read `*p` after a `drop` parameter took it, if the callee does not read it: `free` does not.

## Steps

1. Only for callees whose `drop` parameter is declared without a read of the contents; decide how that is said. A destructor does read.
2. `memset_explicit` and volatile stores stay.

## Done when

- `p->a = 0; free(p);` has no store. `p->a = 0; destroy(p);` has one, and so has `memset_explicit`.
- `make test` passes; code compiled with `-ccompat` is identical.

## Visible tests

- The three cases in `test_yasc_facts.py`, written first.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
