# x86-run-option: `-run` runs the program, or is refused

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/x86_64_target.md)
**Hidden tests:** 0 files

## Goal

`x86_64-yasc -run x.c` runs nothing: it writes `a.out` and exits with 0, also when `main` returns 7. `libtcc.h` declares `tcc_run` and
`tcc_relocate`, but no source file defines them.

## Steps

1. Until it works, make `-run` an error that says it is not supported, on every target.
2. Decide whether it is wanted. If not, remove the option and the two declarations, and stop here.
3. If yes: load the linked image into memory and call `main` with the arguments after the file name.

## Done when

- `-run` on a program that prints a line and returns 7 prints it and exits with 7, or the option fails with a message.
- No `a.out` is written.

## Visible tests

- That program, written first, on the host compiler.

## Hidden tests

- None.

## Not in this task

- `-run` on the board.
