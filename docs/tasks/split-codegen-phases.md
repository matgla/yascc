# split-codegen-phases: code generation is five functions

**Status:** open · **Fix complexity:** M · **Depends on:** split-codegen-state · **Board:** no
**Plan:** [the plan](../plans/large_function_splitting.md)
**Hidden tests:** 0 files

## Goal

With the state in structs the phases can be taken out: mappings, frame and the dry-run decision, one pass, finish and backpatch.

## Steps

1. One phase per commit, in the order of the plan (2.2).
2. Keep cold phases out of line where the compiler would put them back (`noinline` with a comment).
3. The plan's line numbers are old; go by its descriptions.

## Done when

- `tcc_ir_codegen_generate` is under 2 KB, and no new function has a larger frame than it had.
- The self-hosted compiler executes no more instructions.
- `scripts/corpus_identity.py`: every object is identical.
- `make test` passes; compile time over the corpus is within 1%.

## Visible tests

- The suites as they are; no result changes.

## Hidden tests

- None.

## Not in this task

- The switch over the operations.
