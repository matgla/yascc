# yasc-facts-valid-pointee: a parameter that cannot be null can be read early

**Status:** open · **Fix complexity:** L · **Depends on:** yasc-facts-subflags · **Board:** no
**Plan:** [the plan](../static_analysis_todo.md)
**Hidden tests:** 0 files

## Goal

O3. A yasc parameter without `?` can be read for `sizeof(*p)` bytes as long as it is alive. So a load may leave a loop that runs zero
times, and an `if` around a load can become a select.

## Steps

1. Record the fact for the function's own parameters, and its end: a move, a `drop`, a `takes`.
2. LICM: hoist such a load without a test of the trip count.
3. `if_convert`: allow it in an arm.
4. Only offset 0 up to the size. `p[i]` gets nothing, as yasc checks no bounds.

## Done when

- A case for each that fires, and ones with `?`, after a `drop` and with `p[1]` that do not.
- `make test` passes; code compiled with `-ccompat` is identical.

## Visible tests

- The cases in `test_yasc_facts.py`, written first; the ones that must not fire use an unmapped address.

## Hidden tests

- None.

## Not in this task

- Folding null tests; `yasc-facts-nonnull`.
