# kernel-bool-tails: a bool from an inlined predicate goes straight to its use

**Status:** open · **Fix complexity:** M · **Depends on:** o2-thread-inlined-bool, kernel-battery-rerun · **Board:** no
**Plan:** [the report](../plans/perf/kernel-uaccess-access-ok-outlined-bool-tail.md)
**Hidden tests:** 0 files

## Goal

After `o2-thread-inlined-bool` the tails at a join and at a return are left: the 0/1 is built with `ite`, moved, zero-extended and
compared. In `validate_data_relocs` the 0/1 in r8 is turned into 67/0 in r5, and then tested again.

## Steps

1. Thread a constant that reaches a second SETIF or SELECT through a phi, not only a branch.
2. Drop the `uxtb` of a value that is 0 or 1 on every path, call results of `_Bool` functions included (the ABI says so).

## Done when

- `validate_data_relocs` (`perf/repro`) has no `ite` in its loop (today two).
- The caller of a `_Bool` function tests `r0` without an extension.
- The five checks at the end of the [o2 plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Written first: a program in `test_qemu.py` for the results, and a check of the disassembly in `test_codegen_asm.py` as a strict xfail
  that gcc's code already passes.

## Hidden tests

- None.

## Not in this task

- Loop conditions; `o2-thread-inlined-bool` has them.
