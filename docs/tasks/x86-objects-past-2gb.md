# x86-objects-past-2gb: code can address a global beyond 2 GB

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/x86_64_target.md)
**Hidden tests:** 0 files

## Goal

`big[600000000]` of a static `int` array computes the address, but the relocations are 32 bits wide. With more than 2 GB of data the link
fails, as it does with gcc's small code model.

## Steps

1. Decide first whether it is wanted: gcc needs `-mcmodel=medium` for it.
2. If yes: that option, and `movabs` with R_X86_64_64 for objects above the limit, in the code generator and the linker.

## Done when

- A program with a 3 GB static array links with the option and reads its last element, also when gcc links it.
- `make test-x86_64` is at its baseline or better; the ARM corpus is identical.

## Visible tests

- The program, written first; it needs no memory, as the array is in `.bss`.

## Hidden tests

- None.

## Not in this task

- `-mcmodel=large`.
