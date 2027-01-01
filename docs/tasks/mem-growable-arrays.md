# mem-growable-arrays: the optimizer has no `realloc` loops written by hand

**Status:** open · **Fix complexity:** M · **Depends on:** mem-small-seq-vector · **Board:** no
**Plan:** [the plan](../plans/memory_abstraction_port.md)
**Hidden tests:** 0 files

## Goal

Left are `cmp_eq.c` (if not done), `gvn.c` (`undo_stack`, `pool_chunks`, `cands`, `stack`), `load_cse.c` (`work`), `global_addr_hoist.c`
(`classes`, `uses`, two `inserts`) and `const_var_prop.c` (`var_info`).

## Steps

1. One file per commit. Small arrays that live in one scope become `small_seq_vector`, large ones `scoped_vector`.
2. Measure the sizes first and choose the inline capacity from them; the plan describes how it was done for `vrp.c`.

## Done when

- `grep tcc_realloc` finds no array of its own in the five files. The instruction array and `instr_to_block` in `gvn.c` belong to the IR
  and stay.
- `scripts/corpus_identity.py`: every object is identical.
- `make test` passes; compile time over the corpus is within 1%.

## Visible tests

- The suites as they are; no result changes.

## Hidden tests

- None.

## Not in this task

- State shared by several functions; `mem-pass-state`.
