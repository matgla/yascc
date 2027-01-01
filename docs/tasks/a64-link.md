# a64-link: our linker makes Linux executables

**Status:** open · **Fix complexity:** L · **Depends on:** a64-gen-memory-calls · **Board:** no
**Plan:** [step 5](../plans/arm64/05_elf_link_runtime.md)
**Hidden tests:** 0 files

## Goal

Until then gcc links the programs of the gate.

## Steps

1. `arm64-link.c` from before `d1dae41877`, for the relocations.
2. One program per relocation, linked by gcc from our object.
3. First static, then PIE with PLT and GOT against glibc.
4. Segments aligned to 64 KB; the Pi's kernel has 16 KB pages.

## Done when

- The whole gate is linked by `aarch64-yasc` and runs under QEMU and on the Pi.
- The aarch64 baseline loses nothing.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The gate; the programs each task names.

## Hidden tests

- None.

## Not in this task

- `-shared`.
