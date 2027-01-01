# a64-props-rest: frontend, objects and driver ask for properties, not for a target

**Status:** open · **Fix complexity:** M · **Depends on:** a64-props-ir, a64-props-opt · **Board:** no
**Plan:** [step 0](../plans/arm64/00_target_properties.md)
**Hidden tests:** 0 files

## Goal

What is left: predefines, token lists, relocations, DWARF registers, the Linux layout.

## Steps

1. `TCC_ELF_LINUX_LAYOUT`; tables of relocations and DWARF registers by target.
2. `TARGET_PREDEFS` and `TARGET_TOKS` in the target's header.
3. Delete the upstream `TCC_TARGET_ARM64` and `TCC_TARGET_MACHO` code (14 files); nothing builds it.

## Done when

- The count of `a64-props-gate` is 0, and its check is now "none".
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The identity check.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
