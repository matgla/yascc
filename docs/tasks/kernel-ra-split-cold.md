# kernel-ra-split-cold: a value spilled for a cold call is in a register in the loop

**Status:** open · **Fix complexity:** L · **Depends on:** kernel-battery-rerun · **Board:** no
**Plan:** [the report](../plans/perf/kernel-romfs-load-name-scan-and-reader-tail.md)
**Hidden tests:** 0 files

## Goal

`FileHeader.load` keeps two values on the stack for its whole body because of calls on rare paths, and it reloads constants it could make
again. 4 to 6 instructions a call.

## Steps

1. First the constants: a spilled value that is one constant is made again at its use (`remat`), if it is one or two instructions.
2. Then split the range of the others around the cold call: store before it, load after it. `ra_split_spilled` has the mechanics.
3. Use `ir_is_noreturn` paths and the loop depth to say what is cold.

## Done when

- The reduced case (`perf/repro/kernel-romfs-load-name-scan-and-reader-tail.c`) has no stack access in its loop.
- The five checks at the end of the [o2 plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Written first: a program in `test_qemu.py` for the results, and a check of the disassembly in `test_codegen_asm.py` as a strict xfail
  that gcc's code already passes.

## Hidden tests

- None.

## Not in this task

- Profiles.
