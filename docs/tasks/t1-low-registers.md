# t1-low-registers: the allocator gives out r0-r7 only

**Status:** open · **Fix complexity:** M · **Depends on:** t1-gate · **Board:** no
**Plan:** [the plan](../plans/thumb1_baseline_target.md)
**Hidden tests:** 0 files

## Goal

Most 16-bit instructions reach only r0-r7. r8-r12 are useful for copies only.

## Steps

1. The profile tells the allocator its registers; r8-r11 only for spills by `mov`, if at all.
2. Scratch registers of the backend come from the low ones; count what -O0 reserves.

## Done when

- No `thop_emit` failure names a high register.
- Code for ARMv8-M Mainline is identical over the corpus.

## Visible tests

- The gate.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
