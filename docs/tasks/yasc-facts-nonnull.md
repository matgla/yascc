# yasc-facts-nonnull: a test of a pointer that cannot be null is folded, if asked for

**Status:** open · **Fix complexity:** M · **Depends on:** yasc-facts-subflags · **Board:** no
**Plan:** [the plan](../static_analysis_todo.md)
**Hidden tests:** 0 files

## Goal

O7. `p == 0` on a pointer without `?` is false. It is off by default: a boot loader may test corrupted input on purpose.

## Steps

1. An option of its own, off.
2. `(T *?)p == 0` is always kept; that is how a test is written on purpose.

## Done when

- With the option the test and its dead branch are gone, without it the code does not change.
- `make test` passes; code compiled with `-ccompat` is identical.

## Visible tests

- Both cases in `test_yasc_facts.py`, written first.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
