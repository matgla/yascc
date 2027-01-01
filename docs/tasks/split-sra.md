# split-sra: `sra_objects` is four functions

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/large_function_splitting.md)
**Hidden tests:** 0 files

## Goal

35,905 bytes in one function: collecting addresses, types and bounds, checking, rewriting.

## Steps

1. A `SraCtx` with the shared arrays, then one phase per commit as in the plan (3.2).

## Done when

- No function of `sra.c` is larger than 12 KB.
- `scripts/corpus_identity.py`: every object is identical.
- `make test` passes; compile time over the corpus is within 1%.

## Visible tests

- The suites as they are; no result changes.

## Hidden tests

- None.

## Not in this task

- Changing what it accepts.
