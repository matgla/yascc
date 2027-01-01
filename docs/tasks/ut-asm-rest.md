# ut-asm-rest: the rest of the Thumb assembler is covered

**Status:** open · **Fix complexity:** L · **Depends on:** ut-asm-mem · **Board:** no
**Plan:** [the plan](../plans/backend_unit_test_coverage.md)
**Hidden tests:** 0 files

## Goal

Covered today: `arm-thumb-asm.c` 21%, less what `ut-asm-mem` adds.

## Steps

1. Cards B17 to B20, one commit each: operands, branches and block transfers, VFP, the rest.

## Done when

- `arm-thumb-asm.c` is at 75% or more in `make -C tests/unit/arm/armv8m coverage`.
- `make ut` passes from a clean build, without leaks.

## Visible tests

- The new tests. Expected bytes come from the encoder tests (`test_thop_*`), never from the code under test alone.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
