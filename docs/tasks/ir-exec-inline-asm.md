# ir-exec-inline-asm: inline asm is an event in the IR interpreter

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/formal_checks.md)
**Hidden tests:** 0 files

## Goal

A function with inline asm is not checked at all (16 functions of `vec-cvt-1.c` alone). What the asm computes does not matter for the
comparison: the same text with the same inputs must happen in the same order.

## Steps

1. INLINE_ASM is an event with its text and input values. Its outputs are values made from the event, equal in both runs.
2. Memory clobbers and `m` operands: the whole visible memory is an input, and the clobbered part an output.
3. `asm goto`: choose the label from the same value.

## Done when

- INLINE_ASM and ASM_INPUT are no reason for "unsupported" over `tests/ir_tests` at `-O2`.

## Visible tests

- A program where a pass may move a load over the asm and one where it may not.

## Hidden tests

- None.

## Not in this task

- Running the asm.
