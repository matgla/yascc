# ut-ssa-opt-arm: the ARM fusions of the SSA optimizer are covered

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/backend_unit_test_coverage.md)
**Hidden tests:** 0 files

## Goal

Covered today: `ssa_opt_arm.c` 53% (396 of 739 lines).

## Steps

1. Card B4: each `ssa_gen_arm_fuse_*`, once where it fires and once for every condition that stops it.

## Done when

- `ssa_opt_arm.c` is at 90% or more in `make -C tests/unit/arm/armv8m coverage`.
- `make ut` passes from a clean build, without leaks.

## Visible tests

- The new tests. Expected bytes come from the encoder tests (`test_thop_*`), never from the code under test alone.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
