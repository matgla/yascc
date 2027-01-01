# ut-gen-alu: arithmetic of the Thumb backend is covered

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/backend_unit_test_coverage.md)
**Hidden tests:** 0 files

## Goal

Covered today: `arm-thumb-alu.c` 40% (762 of 1,893 lines).

## Steps

1. Cards B9 and B10: multiplication by a table of constants, 64-bit shifts by 0, 1, 31, 32, 33 and 63, immediate and register forms.

## Done when

- `arm-thumb-alu.c` is at 70% or more in `make -C tests/unit/arm/armv8m coverage`.
- `make ut` passes from a clean build, without leaks.

## Visible tests

- The new tests. Expected bytes come from the encoder tests (`test_thop_*`), never from the code under test alone.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
