# ut-genfunc-binary: a test binary links the function generator

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/backend_unit_test_coverage.md)
**Hidden tests:** 0 files

## Goal

Covered today: `generators/function.c` and `generators/regalloc.c` 0%; no binary contains them.

## Steps

1. Card B21: a new binary that includes both files, with the stubs the linker asks for.
2. Card B0: the lists of binaries in the docs.

## Done when

- An empty suite runs in the new binary, which is part of `make ut` and in `make -C tests/unit/arm/armv8m coverage`.
- `make ut` passes from a clean build, without leaks.

## Visible tests

- The new tests. Expected bytes come from the encoder tests (`test_thop_*`), never from the code under test alone.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
