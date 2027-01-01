# ut-gen-call: calls of the Thumb backend are covered

**Status:** open · **Fix complexity:** L · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/backend_unit_test_coverage.md)
**Hidden tests:** 0 files

## Goal

Covered today: `arm-thumb-call.c` 21% (664 of 3,100 lines).

## Steps

1. Card B6: stack arguments, 64-bit and struct arguments, floats under both ABIs, cycles in the parallel move.
2. Card B12, for the branches: `cbz`/`cbnz`, patching, condition codes.

## Done when

- `arm-thumb-call.c` is at 55% or more in `make -C tests/unit/arm/armv8m coverage`.
- `make ut` passes from a clean build, without leaks.

## Visible tests

- The new tests. Expected bytes come from the encoder tests (`test_thop_*`), never from the code under test alone.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
