# ut-outline: the `-Os` outliner is covered

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/backend_unit_test_coverage.md)
**Hidden tests:** 0 files

## Goal

Covered today: `thumb-outline.c` 1% (8 of 632 lines).

## Steps

1. No card exists. Give it a stream of instructions with repeated parts: what it takes, what it must not take (branches into the middle,
   `sp`, `lr`, IT blocks, the literal pool), and the choice between overlapping parts.

## Done when

- `thumb-outline.c` is at 70% or more in `make -C tests/unit/arm/armv8m coverage`.
- `make ut` passes from a clean build, without leaks.

## Visible tests

- The new tests. Expected bytes come from the encoder tests (`test_thop_*`), never from the code under test alone.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
