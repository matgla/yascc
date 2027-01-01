# kernel-inline-guard-prefix: the cheap tests at the start of a function are inlined, its loop is not

**Status:** open · **Fix complexity:** L · **Depends on:** kernel-inline-bottom-up · **Board:** no
**Plan:** [the report](../plans/perf/kernel-mem-eql-outlined-generic-equality.md)
**Hidden tests:** 0 files

## Goal

`mem.eql` returns at once in 48% of its calls, because the lengths differ. Only that test should be at the call site.

## Steps

1. Recognise a body that starts with pure tests of its arguments which end in `return constant`, followed by the rest.
2. Expand the tests at the call; call the unchanged function for the rest. The tests are pure, so running them twice is correct.
3. Use it only where the prefix is small; `inline:guard_head` already does a similar thing for functions without a loop.

## Done when

- The calls of `mem_eql` in the kernel go down by the mismatches (12,988 of 26,837 in the battery).
- The five checks at the end of the [o2 plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Written first: a program in `test_qemu.py` for the results, and a check of the disassembly in `test_codegen_asm.py` as a strict xfail
  that gcc's code already passes.

## Hidden tests

- None.

## Not in this task

- Cloning a body for constant lengths.
