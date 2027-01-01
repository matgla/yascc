# diag-mmap-ownership: an owned pointer can have another "none" than null

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the open items](../static_analysis_todo.md)
**Hidden tests:** 0 files

## Goal

`mmap` returns `MAP_FAILED`, which is not null, so its result cannot be `owned` with a `?`.

## Steps

1. Decide the spelling together with the user; it is a change of the language.
2. Let the null state of `lifetime.c` hold for the declared value.
3. Annotate `mmap` and `munmap` in `sys/yasc`.

## Done when

- A leak of a mapping is reported, and the path after `== MAP_FAILED` is not.
- `make test` passes; a file that compiled before still compiles, unless the goal says otherwise.

## Visible tests

- A test file for it, written first.

## Hidden tests

- None.

## Not in this task

- Handles that are not pointers.
