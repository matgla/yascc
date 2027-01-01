# split-codegen-ops: the big cases of the code generator's switch are functions

**Status:** open · **Fix complexity:** M · **Depends on:** split-codegen-phases · **Board:** no
**Plan:** [the plan](../plans/large_function_splitting.md)
**Hidden tests:** 0 files

## Goal

The cases for multiplication, `ADD`/`SUB`/`CMP`, loads, stores, indexed access and branches are 100 to 210 lines each.

## Steps

1. A static function per family, one commit each, as the plan lists them.
2. Rare operations together in one cold function.

## Done when

- No case of the switch is longer than 20 lines.
- The self-hosted compiler executes no more instructions.
- `scripts/corpus_identity.py`: every object is identical.
- `make test` passes; compile time over the corpus is within 1%.

## Visible tests

- The suites as they are; no result changes.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
