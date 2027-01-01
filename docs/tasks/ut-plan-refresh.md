# ut-plan-refresh: the plan of the unit tests names the files that exist

**Status:** open · **Fix complexity:** S · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/backend_unit_test_coverage.md)
**Hidden tests:** 0 files

## Goal

The cards B5 to B15 send the reader to `arm-thumb-gen.c`, where most of their functions no longer are, and the table of coverage is from
2026-07-19.

## Steps

1. Put today's numbers in: 42% for all sources.
2. Name the file of each function in the cards, and add a card for `thumb-outline.c`.
3. Correct "ten binaries" in `docs/writing_unit_tests.md`.

## Done when

- Every function a card names is in the file it says.
- `make ut` passes from a clean build, without leaks.

## Visible tests

- None.
- The new tests. Expected bytes come from the encoder tests (`test_thop_*`), never from the code under test alone.

## Hidden tests

- None.

## Not in this task

- Writing tests.
