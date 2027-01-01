# split-lifetime-instr: `lt_instr` is four functions

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/large_function_splitting.md)
**Hidden tests:** 0 files

## Goal

33,275 bytes that handle one instruction for `-Wlifetime`. `tcc_ir_lifetime_check` is
another 26,151.

## Steps

1. Dereferences and read-only checks, aliases, calls, nullability and returns, as in the plan (3.3); one commit each.
2. Order matters: a call reads the state before it changes it. Keep the order of the checks, so the messages stay in order.

## Done when

- No function of `lifetime.c` is larger than 12 KB.
- All messages of the yasc tests are the same, in the same order.
- `scripts/corpus_identity.py`: every object is identical.
- `make test` passes; compile time over the corpus is within 1%.

## Visible tests

- The suites as they are; no result changes.

## Hidden tests

- None.

## Not in this task

- New checks.
