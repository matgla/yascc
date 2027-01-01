# t1-div: division works without T32

**Status:** open · **Fix complexity:** S · **Depends on:** t1-gate · **Board:** no
**Plan:** [the plan](../plans/thumb1_baseline_target.md)
**Hidden tests:** 0 files

## Goal

ARMv8-M Baseline has SDIV and UDIV, but its profile says it does not and the instruction's shape asks for T32. ARMv6-M has none and needs
the helper.

## Steps

1. `.div = 1` in `THOP_PROFILE_ARMV8M_BASE_CORE`; `THOP_SHAPE_DIV` asks for `div` only.
2. Without `div`, call `__aeabi_idiv` and `__aeabi_uidiv`, and the `mod` variants for a remainder.

## Done when

- `a / b` and `a % b` compile for both and give gcc's results (today: "no variant matched").
- Code for ARMv8-M Mainline is identical over the corpus.

## Visible tests

- A program with division at the limits, run on both machines.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
