# split-codegen-state: the state of `tcc_ir_codegen_generate` is in two structs

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/large_function_splitting.md)
**Hidden tests:** 0 files

## Goal

The function is 54,355 bytes, the largest of the compiler. About 25 locals live through all of it, which makes a split by hand impossible
to review.

## Steps

1. `CGState` for a function and `CGPassState` for one of its three passes, as the plan lists them.
2. Move the locals into them in several commits, without moving code.
3. The `ir->codegen_*` pointers that the backend reads stay where they are.

## Done when

- No local of the function is used in more than one phase.
- `scripts/corpus_identity.py`: every object is identical.
- `make test` passes; compile time over the corpus is within 1%.

## Visible tests

- The suites as they are; no result changes.

## Hidden tests

- None.

## Not in this task

- Moving code; `split-codegen-phases`.
