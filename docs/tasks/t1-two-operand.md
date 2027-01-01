# t1-two-operand: arithmetic uses the two-operand forms

**Status:** open · **Fix complexity:** M · **Depends on:** t1-gate · **Board:** no
**Plan:** [the plan](../plans/thumb1_baseline_target.md)
**Hidden tests:** 0 files

## Goal

The 16-bit `muls`, `ands`, `lsls` and others need the result in a source register. The wrappers have no fallback for three different
registers.

## Steps

1. In the ALU wrappers: without T32 emit `mov rd, rn`, then the short form. If `rd` is the other source, swap or use a scratch register.
2. Immediates that do not fit come from the literal pool or are built by shifts.
3. Multiplication by a constant with `lsls` and `adds`, without a shifted operand.
4. They set the flags: check what is live.

## Done when

- `mul`, `and`, `orr`, `eor`, `mvn`, `lsl`, `add` and `sub` are gone from the histogram at `-O0`.
- Code for ARMv8-M Mainline is identical over the corpus.

## Visible tests

- Unit tests of the wrappers with all equal and different registers.

## Hidden tests

- None.

## Not in this task

- Registers above r7.
