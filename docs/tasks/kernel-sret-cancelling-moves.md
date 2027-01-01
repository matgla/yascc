# kernel-sret-cancelling-moves: the arguments of a call are not swapped and swapped back

**Status:** open · **Fix complexity:** S · **Depends on:** kernel-battery-rerun · **Board:** no
**Plan:** [the report](../plans/perf/kernel-romfs-fileheader-return-copies.md)
**Hidden tests:** 0 files

## Goal

`create_file_header` begins with `mov r0,r1; mov r1,r2; mov r2,r1; mov r1,r0`: four moves that leave two registers as they were.

## Steps

1. Find a small function with a struct return that shows it, or close this task if none does.
2. See whether the parallel move of the call, the hints of the allocator, or two separate moves of the same pair make it; fix it there.

## Done when

- The small function has at most the moves gcc has.
- The five checks at the end of the [o2 plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Written first: a program in `test_qemu.py` for the results, and a check of the disassembly in `test_codegen_asm.py` as a strict xfail
  that gcc's code already passes.

## Hidden tests

- None.

## Not in this task

- Copies of the struct itself.
