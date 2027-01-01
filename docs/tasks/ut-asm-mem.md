# ut-asm-mem: memory instructions of the assembler are covered

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/backend_unit_test_coverage.md)
**Hidden tests:** 0 files

## Goal

Covered today: `arm-thumb-asm.c` 21% (694 of 3,246 lines).

## Steps

1. Card B16: every `ldr`/`str` form, literals, writeback, and the errors.

## Done when

- `thumb_single_memory_transfer_opcode` and its literal variant are at 85% or more in `make -C tests/unit/arm/armv8m coverage`.
- `make ut` passes from a clean build, without leaks.

## Visible tests

- The new tests. Expected bytes come from the encoder tests (`test_thop_*`), never from the code under test alone.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
