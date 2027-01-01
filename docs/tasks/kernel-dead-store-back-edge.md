# kernel-dead-store-back-edge: a store that the next turn overwrites is removed

**Status:** open · **Fix complexity:** M · **Depends on:** kernel-battery-rerun · **Board:** no
**Plan:** [the report](../plans/perf/kernel-mem-eql-outlined-generic-equality.md)
**Hidden tests:** 0 files

## Goal

`strd` at the end of a loop body writes 8 bytes that the head of the loop overwrites before any read. Dead store elimination does not look
across the back edge; the header walk of `get_file_header` ran it 9,265 times.

## Steps

1. Write the small program: a slice kept in a stack slot, written at the latch and again at the head, read only after the loop and not at
   all (two cases; only the second is dead).
2. In `source/opt/ssa/dce/dead_stores.c`: solve "overwritten before read" over the CFG instead of in a line, for slots whose address does
   not escape.

## Done when

- The dead store of the small program is gone, the live one stays.
- The stores in `get_file_header`'s walk loop go down by one a turn.
- The five checks at the end of the [o2 plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Written first: a program in `test_qemu.py` for the results, and a check of the disassembly in `test_codegen_asm.py` as a strict xfail
  that gcc's code already passes.

## Hidden tests

- None.

## Not in this task

- Stores to globals and through pointers.
