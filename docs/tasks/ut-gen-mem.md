# ut-gen-mem: loads and stores of the Thumb backend are covered

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/backend_unit_test_coverage.md)
**Hidden tests:** 0 files

## Goal

Covered today: `arm-thumb-mem.c` 20% (148 of 707 lines).

## Steps

1. Card B5: spilled operands, 64-bit pairs, offsets too large for the instruction, `strd`/`ldrd`, post-increment.

## Done when

- `arm-thumb-mem.c` is at 65% or more in `make -C tests/unit/arm/armv8m coverage`.
- `make ut` passes from a clean build, without leaks.

## Visible tests

- The new tests. Expected bytes come from the encoder tests (`test_thop_*`), never from the code under test alone.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
