# a64-gen-integers: integer code without calls

**Status:** open · **Fix complexity:** L · **Depends on:** a64-gate · **Board:** no
**Plan:** [step 3](../plans/arm64/03_a64_codegen.md)
**Hidden tests:** 0 files

## Goal

The first programs that run: frame, constants, arithmetic, comparisons.

## Steps

1. Frame and callee-saved pairs; slots from `sp`.
2. Constants, arithmetic with register, shifted and immediate operands, multiplication, division, extensions, bit-fields.
3. `cmp`, `cset`, `csel`, branches, `cbz` and `tbz`, and branches that do not reach.

## Done when

- The first programs of the gate that need neither calls nor globals pass at `-O0`.
- The aarch64 baseline grows and loses nothing.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The gate; the programs each task names.

## Hidden tests

- None.

## Not in this task

- Calls and memory beyond the frame.
