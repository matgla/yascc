# t1-calls-branches: calls, prologues, branches and switches use 16-bit forms

**Status:** open · **Fix complexity:** M · **Depends on:** t1-memory · **Board:** no
**Plan:** [the plan](../plans/thumb1_baseline_target.md)
**Hidden tests:** 0 files

## Goal

`push` cannot save r8-r11, a conditional branch reaches 256 bytes, and there is no IT block.

## Steps

1. Save high registers through low ones.
2. A branch that does not reach becomes the inverse one over a `b`.
3. SELECT and SETIF as branches; switch tables without `tbb`.

## Done when

- At `-O0` every program of the gate compiles and runs for both machines.
- Code for ARMv8-M Mainline is identical over the corpus.

## Visible tests

- A function longer than 2 KB with branches over all of it.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
