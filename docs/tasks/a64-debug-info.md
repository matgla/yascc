# a64-debug-info: gdb works with our programs

**Status:** open · **Fix complexity:** M · **Depends on:** a64-link · **Board:** no
**Plan:** [step 5](../plans/arm64/05_elf_link_runtime.md)
**Hidden tests:** 0 files

## Goal

DWARF register numbers and CFI of aarch64.

## Steps

1. `tccdbg.c`: a table per target.
2. CFA = x29 + 16.

## Done when

- gdb on the Pi steps, prints locals and shows a backtrace; `backtrace()` works.
- The aarch64 baseline loses nothing.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The gate; the programs each task names.

## Hidden tests

- None.

## Not in this task

- Optimized code beyond what ARM has.
