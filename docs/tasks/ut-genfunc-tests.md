# ut-genfunc-tests: the function generator is covered

**Status:** open · **Fix complexity:** L · **Depends on:** ut-genfunc-binary · **Board:** no
**Plan:** [the plan](../plans/backend_unit_test_coverage.md)
**Hidden tests:** 0 files

## Goal

Covered today: `generators/function.c` 0 of 1,278 lines, `generators/regalloc.c` 0 of 844.

## Steps

1. Card B22: leaf functions and tail calls. The best value for a line.
2. Card B23: each stage of the register allocation.
3. Card B24: one function from start to end.

## Done when

- `regalloc.c` is at 55% and `function.c` at 40% or more in `make -C tests/unit/arm/armv8m coverage`.
- `make ut` passes from a clean build, without leaks.

## Visible tests

- The new tests. Expected bytes come from the encoder tests (`test_thop_*`), never from the code under test alone.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
