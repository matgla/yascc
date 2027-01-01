# ut-arm-link: the relocations and the PLT are covered

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/backend_unit_test_coverage.md)
**Hidden tests:** 0 files

## Goal

Covered today: `arm-link.c` 44% (246 of 551 lines).

## Steps

1. Card B3: extend the table in `test_arm_link.c` by every relocation type `relocate` knows, with the largest and smallest value that fits
   and the first that does not.
2. The PLT and its entries.

## Done when

- `arm-link.c` is at 90% or more in `make -C tests/unit/arm/armv8m coverage`.
- `make ut` passes from a clean build, without leaks.

## Visible tests

- The new tests. Expected bytes come from the encoder tests (`test_thop_*`), never from the code under test alone.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
