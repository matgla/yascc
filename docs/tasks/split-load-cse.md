# split-load-cse: the block loop of `load_cse` is a function per kind of instruction

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/large_function_splitting.md)
**Hidden tests:** 0 files

## Goal

`gload_process_block` is 25,684 bytes: loads, stores, calls and barriers in one loop.

## Steps

1. `gload_handle_load`, `gload_handle_store`, `gload_handle_call_or_barrier`, as in the plan (3.4).

## Done when

- No function of `load_cse.c` is larger than 12 KB.
- `scripts/corpus_identity.py`: every object is identical.
- `make test` passes; compile time over the corpus is within 1%.

## Visible tests

- The suites as they are; no result changes.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
