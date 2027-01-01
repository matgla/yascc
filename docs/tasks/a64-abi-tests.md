# a64-abi-tests: the ABI test makes programs for aarch64

**Status:** open · **Fix complexity:** S · **Depends on:** a64-gate · **Board:** no
**Plan:** [step 2](../plans/arm64/02_test_gate.md)
**Hidden tests:** 0 files

## Goal

`test_x86_64_abi.py` links half a program from gcc with half from us. Its generator is needed for aarch64 and for macOS.

## Steps

1. Move the generator to a module of its own.
2. gcc for aarch64 on the development machine, or the gcc half on the Pi.
3. Struct sizes 1 to 40, one to five equal floats, mixed, varargs, complex.

## Done when

- With gcc on both sides the aarch64 programs pass.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- gcc against gcc.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
