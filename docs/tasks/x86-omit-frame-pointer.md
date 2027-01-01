# x86-omit-frame-pointer: `rbp` holds a value in functions that need no frame pointer

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/x86_64_target.md)
**Hidden tests:** 0 files

## Goal

`rbp` is always the frame pointer, so there is one callee-saved register fewer than gcc has. `stringsearch` shows it.

## Steps

1. Address the frame from `rsp` when its size is fixed: no VLA, no over-aligned argument area, no nested function.
2. Give `rbp` to the allocator as the last callee-saved register.
3. CFI from `rsp`.

## Done when

- `stringsearch` runs faster, and the geometric mean of the plan's table does not get worse (0.925).
- A backtrace in gdb works at `-O2 -g`.
- `make test-x86_64` is at its baseline or better; the ARM corpus is identical.

## Visible tests

- `test_x86_64_abi.py` and the gate.

## Hidden tests

- None.

## Not in this task

- `-O0`.
