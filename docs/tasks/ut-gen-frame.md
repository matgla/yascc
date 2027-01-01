# ut-gen-frame: prologue, epilogue and nested functions are covered

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/backend_unit_test_coverage.md)
**Hidden tests:** 0 files

## Goal

Covered today: `arm-thumb-frame.c` 33% (209 of 620 lines).

## Steps

1. Card B7: which registers are saved, frame sizes around each limit of an immediate, FP registers, the trampoline of a nested function.

## Done when

- `arm-thumb-frame.c` is at 70% or more in `make -C tests/unit/arm/armv8m coverage`.
- `make ut` passes from a clean build, without leaks.

## Visible tests

- The new tests. Expected bytes come from the encoder tests (`test_thop_*`), never from the code under test alone.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
