# a64-gen-memory-calls: globals, memory and simple calls

**Status:** open · **Fix complexity:** M · **Depends on:** a64-gen-integers · **Board:** no
**Plan:** [step 3](../plans/arm64/03_a64_codegen.md)
**Hidden tests:** 0 files

## Goal

With these most programs of the gate can run at `-O0`.

## Steps

1. `adrp` with `:lo12:`, the GOT for external data.
2. Loads and stores of every width, indexed and post-increment; `ldp` and `stp`; spills and block copies.
3. `bl` and `blr` with scalar arguments, results in x0.

## Done when

- `hello` runs under QEMU and on the Pi.
- The aarch64 baseline grows and loses nothing.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The gate; the programs each task names.

## Hidden tests

- None.

## Not in this task

- Structs as arguments.
