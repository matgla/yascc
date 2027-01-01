# kernel-search-loop-unroll: a search of at most 16 elements of a constant table is unrolled

**Status:** open · **Fix complexity:** L · **Depends on:** kernel-battery-rerun · **Board:** no
**Plan:** [the report](../plans/perf/kernel-romfs-load-name-scan-and-reader-tail.md)
**Hidden tests:** 0 files

## Goal

The name scan of ROMFS compares each byte in a loop with a constant number of turns and an exit. LLVM unrolls it and saves about 2
instructions a byte.

## Steps

1. Extend `ssa:loop_unroll` to loops with a constant bound and one more exit; the exit values differ per copy.
2. Limit it by the size of the body times the turns. Not at `-Os`.

## Done when

- The scan of the repro executes at most 4 instructions a byte.
- `.text` of the kernel grows by less than 1 KB.
- The five checks at the end of the [o2 plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Written first: a program in `test_qemu.py` for the results, and a check of the disassembly in `test_codegen_asm.py` as a strict xfail
  that gcc's code already passes.

## Hidden tests

- None.

## Not in this task

- Loops without a constant bound.
