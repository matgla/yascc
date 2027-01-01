# mem-pass-state: the state of each pass has one owner that frees it

**Status:** open · **Fix complexity:** M · **Depends on:** mem-growable-arrays · **Board:** no
**Plan:** [the plan](../plans/memory_abstraction_port.md)
**Hidden tests:** 0 files

## Goal

`gvn.c` keeps `param_mutated` and `undo_stack` in file globals; `cprop.c`, `global_addr_hoist.c`, `load_cse.c` and `var_tmp_fwd.c`
allocate state that other functions free.

## Steps

1. For each: is it used in one scope (then it moves there), or by several functions (then a struct with `_init` and `_free`, freed through
   `defer`)?
2. Write the decision for each in the plan.

## Done when

- No pass of the optimizer keeps allocated state in a file global.
- The plan has no open item and is deleted, or says what is left and why.
- `scripts/corpus_identity.py`: every object is identical.
- `make test` passes; compile time over the corpus is within 1%.

## Visible tests

- The suites as they are; no result changes.

## Hidden tests

- None.

## Not in this task

- The IR's own arrays.
