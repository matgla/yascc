# kernel-shrink-wrap: an early exit does not save registers it does not use

**Status:** open · **Fix complexity:** L · **Depends on:** none · **Board:** no
**Plan:** [the report](../plans/perf/kernel-mem-eql-outlined-generic-equality.md)
**Hidden tests:** 0 files

## Goal

`if (n != m) return 0;` at the top of a function with a loop runs `push` and `pop` of everything the loop needs. In the kernel `mem.eql`
paid for it on 13,113 calls.

## Steps

1. Guard first: early exits before, between and after calls, with VLA, with a frame, with `-g` (the CFI must be right at every
   instruction), a nested function and `setjmp`.
2. After register allocation, find the blocks that need the saved registers or the frame; the save point is their nearest common dominator
   outside every loop.
3. Emit the prologue there, and a bare `bx lr` on paths that never pass it. Start with one save point and functions without a frame.

## Done when

- An early exit that compares two arguments executes no `push` (today: `stmdb`/`ldmia` of six registers).
- `make test-debug` passes with backtraces from both parts of such a function.
- The five checks at the end of the [o2 plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Written first: a program in `test_qemu.py` for the results, and a check of the disassembly in `test_codegen_asm.py` as a strict xfail
  that gcc's code already passes.

## Hidden tests

- None.

## Not in this task

- Several save points in one function.
