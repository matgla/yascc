# yasc-safe-ratchet: the ratchet counts the strict errors, and the examples have none

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../static_analysis_todo.md)
**Hidden tests:** 0 files

## Goal

S1 and S2 made lifetime violations errors. The ratchet of the YasOS tree does not count them by directory yet, so nothing shows whether
the number goes down.

## Steps

1. `scripts/safe_mode_ratchet.py`: count the strict errors and the `unsafe` regions (`-funsafe-report`) for each directory.
2. Fix `examples/yasc` and libc's `tests/annotations`.

## Done when

- The ratchet has a number for each directory, and the two above are at 0.
- `make test` passes; code compiled with `-ccompat` is identical.

## Visible tests

- The ratchet itself.

## Hidden tests

- None.

## Not in this task

- Porting code to yasc.
