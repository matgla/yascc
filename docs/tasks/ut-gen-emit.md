# ut-gen-emit: constants, the literal pool and operands are covered

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/backend_unit_test_coverage.md)
**Hidden tests:** 0 files

## Goal

Covered today: `arm-thumb-emit.c` 37% (499 of 1,327 lines).

## Steps

1. Cards B8 and B11: constants in each encoding, a pool that has to be written early, scratch registers with and without a save.

## Done when

- `arm-thumb-emit.c` is at 70% or more in `make -C tests/unit/arm/armv8m coverage`.
- `make ut` passes from a clean build, without leaks.

## Visible tests

- The new tests. Expected bytes come from the encoder tests (`test_thop_*`), never from the code under test alone.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
