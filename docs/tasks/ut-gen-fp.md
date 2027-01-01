# ut-gen-fp: floating point of the Thumb backend is covered

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/backend_unit_test_coverage.md)
**Hidden tests:** 0 files

## Goal

Covered today: `arm-thumb-fp.c` 13% (128 of 949 lines).

## Steps

1. Hard and soft float, single and double: arithmetic, comparisons with every condition and NaN, conversions, moves between the register
   files.

## Done when

- `arm-thumb-fp.c` is at 65% or more in `make -C tests/unit/arm/armv8m coverage`.
- `make ut` passes from a clean build, without leaks.

## Visible tests

- The new tests. Expected bytes come from the encoder tests (`test_thop_*`), never from the code under test alone.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
