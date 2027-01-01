# kernel-nop-on-path: alignment padding is not executed on a path that falls into it

**Status:** open · **Fix complexity:** S · **Depends on:** none · **Board:** required
**Plan:** [the report](../plans/perf/kernel-validate-reused-copy-local-roundtrip.md)
**Hidden tests:** 0 files

## Goal

A `nop` that aligns a branch target is executed by the code that falls through to it. In the kernel: 4,416 in `names_end` and 4,438 in
`validate_hash`. `validate_data_relocs` of the repro has one before `adds r3, #1` in every turn.

## Steps

1. In `source/ir/codegen.c`, where the alignment is decided: count what falls through. A target inside a loop that is entered by falling
   through gains nothing from a pad that runs each time.
2. Widen a narrow instruction before the pad in place of the `nop` where one is there (`widen_plan` does this for some).

## Done when

- The loop of `validate_data_relocs` (`perf/repro`) has no `nop` that is executed by falling through.
- Cycles on the RP2350 over `tests/benchmarks` do not go up.
- The five checks at the end of the [o2 plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Written first: a program in `test_qemu.py` for the results, and a check of the disassembly in `test_codegen_asm.py` as a strict xfail
  that gcc's code already passes.

## Hidden tests

- None.

## Not in this task

- Alignment of loop heads and functions.
