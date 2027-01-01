# a64-props-ir: `source/ir` asks for properties, not for a target

**Status:** open · **Fix complexity:** M · **Depends on:** a64-props-gate · **Board:** no
**Plan:** [step 0](../plans/arm64/00_target_properties.md)
**Hidden tests:** 0 files

## Goal

The register counts, the allocation order and the width of a register are x86_64 or ARM by `#ifdef`.

## Steps

1. One commit per property.
2. Register counts and the two orders move into the target's description for the allocator.
3. Hooks `remat_imm_cheap`, `has_postinc`, `has_bitfield_extract`.
4. `ir/codegen.c` has ARM's register mask `0x1F7F` in two places; it comes from the target too.

## Done when

- No file under `source/ir` contains `TCC_TARGET_X86_64`.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The identity check.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
