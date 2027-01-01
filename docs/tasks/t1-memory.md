# t1-memory: loads, stores and the frame use 16-bit forms

**Status:** open · **Fix complexity:** L · **Depends on:** t1-two-operand, t1-low-registers · **Board:** no
**Plan:** [the plan](../plans/thumb1_baseline_target.md)
**Hidden tests:** 0 files

## Goal

`str`, `ldr` and `strd` are the first failure in 274 of 599 programs: no negative offsets, small ranges, no pairs, signed loads only with
a register offset.

## Steps

1. Address the frame from `sp` with positive offsets, and through a scratch register past 1,020 bytes.
2. Two words in place of `ldrd`/`strd`.
3. `ldrsb` and `ldrsh` with the offset in a register.

## Done when

- No load or store is in the histogram at `-O0`.
- Code for ARMv8-M Mainline is identical over the corpus.

## Visible tests

- A program with frames around each limit.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
