# kernel-ra-dense-first: a value used in every turn can take a low register from one that is hardly used

**Status:** open · **Fix complexity:** L · **Depends on:** kernel-battery-rerun · **Board:** no
**Plan:** [the report](../plans/perf/kernel-componentiterator-marshalling-blocks-inlining.md)
**Hidden tests:** 0 files

## Goal

In `get_file_header` the slice of the inner loop (112 and 92 uses) gets r9 and fp, because r4-r7 went earlier to values with one use. The
hottest block then cannot use `cbnz`.

## Steps

1. Reduce it to C: a long-lived value used once at each end, and an inner loop with more than four values across a call.
2. In the linear scan (`ra_linear_scan`): when a dense class finds no low register, compare its weight with the holders and move a sparse
   one that has not been used yet in this range.
3. Update the register of the moved class everywhere it is recorded; a check in debug builds compares them.

## Done when

- The reduced loop keeps its two values in r4-r7.
- Code size over the corpus does not go up at any level.
- The five checks at the end of the [o2 plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Written first: a program in `test_qemu.py` for the results, and a check of the disassembly in `test_codegen_asm.py` as a strict xfail
  that gcc's code already passes.

## Hidden tests

- None.

## Not in this task

- A new allocator.
