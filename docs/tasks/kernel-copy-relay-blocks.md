# kernel-copy-relay-blocks: a struct copied through a temporary in another block is copied once

**Status:** open · **Fix complexity:** L · **Depends on:** kernel-battery-rerun · **Board:** no
**Plan:** [the report](../plans/perf/kernel-romfs-fileheader-return-copies.md)
**Hidden tests:** 0 files

## Goal

`X.payload = tmp` in one block and `t = X.payload` after a join are two copies of 160 bytes. `cfw_relay` in `copy_fwd.c` looks only inside
one block.

## Steps

1. Guard first: the relay with an error path that writes another value, with a write to the source between the two, with a partly
   overwritten relay, in a loop.
2. Collect every definition of the relay that reaches the second copy. All of them must be whole copies of the same source, or the path
   must not reach the copy.
3. Use the existing memory checks for "nothing writes the source in between", on all paths.

## Done when

- The reduced case (`perf/repro/kernel-romfs-fileheader-return-copies.c`) has one copy loop fewer.
- Every mistake of the guard shows in its output.
- The five checks at the end of the [o2 plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Written first: a program in `test_qemu.py` for the results, and a check of the disassembly in `test_codegen_asm.py` as a strict xfail
  that gcc's code already passes.

## Hidden tests

- None.

## Not in this task

- Copies through the buffer of a struct return; `kernel-sret-round-trip`.
