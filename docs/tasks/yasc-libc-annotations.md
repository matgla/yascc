# yasc-libc-annotations: libc's yasc headers say `restrict` and `deprecated`

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../static_analysis_todo.md)
**Hidden tests:** 0 files

## Goal

`sys/yasc/string.h` and others leave out the `restrict` of `memcpy`, `strcpy` and `snprintf`, and `tmpnam`, `sprintf`, `strcpy`, `strtok`
and `atoi` are not marked `deprecated`. The headers are also believed without a check, and nothing tells their reader so.

## Steps

1. In the libc tree: add `restrict` as in the C prototypes. This breaks callers that pass a view; they need an exclusive pointer or
   `unsafe`.
2. Mark the five functions; the ratchet then counts their calls.
3. In the README of the headers: their declarations are believed, `tests/annotations` is the only guard.

## Done when

- `tests/annotations` covers each changed function with a call that must be refused.
- The YasOS tree builds.
- `make test` passes; code compiled with `-ccompat` is identical.

## Visible tests

- `tests/annotations`, extended first.

## Hidden tests

- None.

## Not in this task

- New functions.
