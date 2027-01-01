# int128-speed-x86: a 64x64 multiplication is one `mul`

**Status:** open · **Fix complexity:** S · **Depends on:** int128-arithmetic · **Board:** no
**Plan:** [step 6](../plans/arm64/06_int128.md)
**Hidden tests:** 0 files

## Goal

`(unsigned __int128)a * b >> 64` is the most common use, and a call of `__multi3` is slow there.

## Steps

1. An IR operation MULHU64, and its x86_64 code.
2. See that `a + b` of locals stays in registers.

## Done when

- The expression above has one `mul` and no call.
- The ARM corpus is identical; the x86_64 gate is at its baseline or better.

## Visible tests

- A check of the disassembly, a strict xfail before the change.

## Hidden tests

- None.

## Not in this task

- Division.
