# a64-runtime: `aarch64-libtcc1.a`, `-run`, TLS and shared libraries

**Status:** open · **Fix complexity:** M · **Depends on:** a64-link · **Board:** no
**Plan:** [step 5](../plans/arm64/05_elf_link_runtime.md)
**Hidden tests:** 0 files

## Goal

What is needed to use it like any other compiler.

## Steps

1. The library and `make aarch64-runtime`.
2. `-run` on the Pi, with the instruction cache cleared.
3. TLS in an executable, then `-shared` with TLS descriptors.

## Done when

- `-run`, `_Thread_local` and a library loaded by a program from gcc each have a test in the gate.
- The aarch64 baseline loses nothing.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The gate; the programs each task names.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
