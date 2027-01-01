# a64-inline-asm: inline asm and `.S` files

**Status:** open · **Fix complexity:** L · **Depends on:** a64-gen-rest · **Board:** no
**Plan:** [step 9](../plans/arm64/09_inline_asm.md)
**Hidden tests:** 0 files

## Goal

Upstream has a stub only. glibc's headers, our `lib/` and the torture tests need it.

## Steps

1. Encoders shared with the code generator.
2. The parser, then operands with constraints, modifiers and clobbers.
3. The instruction groups of the plan in their order.

## Done when

- No test is excluded because of inline asm.
- Each instruction gives the same word as in gas or `llvm-mc`.
- The aarch64 baseline loses nothing.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The list of instructions with their words, written first.
- The gate; the programs each task names.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
