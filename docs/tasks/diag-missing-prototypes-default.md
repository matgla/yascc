# diag-missing-prototypes-default: `-Wmissing-prototypes` can be on by default

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the open items](../static_analysis_todo.md)
**Hidden tests:** 0 files

## Goal

It gave 815 reports over our C code, 615 of them in the test files of yasvi, and would raise the floor of the ratchet. It is for the trees
that use the compiler, not for the compiler.

## Steps

1. Count again; a default build already prints "no previous prototype" for a plain function, so first find out what of this item is done.
2. Fix the code: `static` where a function is used in one file.
3. Lower the ratchet in the same commit.

## Done when

- Zero reports over our C code, or a written decision that test files are exempt.
- `make test` passes; a file that compiled before still compiles, unless the goal says otherwise.

## Visible tests

- `scripts/safe_mode_ratchet.py` of the YasOS tree.

## Hidden tests

- None.

## Not in this task

- Third-party code.
