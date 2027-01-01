# ut-gen-rest: selects, complex numbers and spills are covered

**Status:** open · **Fix complexity:** M · **Depends on:** ut-gen-emit · **Board:** no
**Plan:** [the plan](../plans/backend_unit_test_coverage.md)
**Hidden tests:** 0 files

## Goal

Covered today: `arm-thumb-gen.c` 38% (749 of 1,951 lines).

## Steps

1. Cards B13 to B15.

## Done when

- `arm-thumb-gen.c` is at 65% or more in `make -C tests/unit/arm/armv8m coverage`.
- `make ut` passes from a clean build, without leaks.

## Visible tests

- The new tests. Expected bytes come from the encoder tests (`test_thop_*`), never from the code under test alone.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
