# kernel-sret-round-trip: a result that is copied out of the return buffer and back stays in it

**Status:** open · **Fix complexity:** L · **Depends on:** kernel-copy-relay-blocks · **Board:** no
**Plan:** [the report](../plans/perf/kernel-romfs-fileheader-return-copies.md)
**Hidden tests:** 0 files

## Goal

`sret_nrvo` merges a local into `*P0`, and the next copy has to read it back from there: two copies of 160 bytes after each recursive
call.

## Steps

1. Do not repeat the rule that was tried ("do not merge a relay local"): it only moved the copy.
2. Decide the merge together with the copies it causes: merge the local whose live range saves the most bytes, and count the copy out of
   `*P0` as a cost.
3. Then look at `*P0 -> t -> *P0` with `&t` passed to a function that only computes an offset.

## Done when

- `get_file_header` copies the header fewer times in its recursive path (two today), and no other kernel function copies more.
- The five checks at the end of the [o2 plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Written first: a program in `test_qemu.py` for the results, and a check of the disassembly in `test_codegen_asm.py` as a strict xfail
  that gcc's code already passes.

## Hidden tests

- None.

## Not in this task

- Returning small structs in registers.
