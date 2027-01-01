# ir-check-section-anchors: the reason for the changed result in `darwin-sections.c` is known

**Status:** open · **Fix complexity:** S · **Depends on:** none · **Board:** no
**Plan:** [the queue](../plans/queue_gcc_dg.md)
**Hidden tests:** 0 files

## Goal

`irexec` says that `foo` returns 0x10a after `ssa:fold` and returned 0x109 before. The function compares addresses of globals, so either
the fold is wrong or the interpreter puts two objects where C does not allow it.

## Steps

1. Dump the IR before and after the pass and name the comparison that changed.
2. C leaves only few address comparisons open (one past the end of an object against the start of another). Decide from that.
3. Fix the fold, or the addresses the interpreter gives, or add a line with the reason to `tests/formal/ir_check_known.txt`.

## Done when

- `scripts/ir_check.py -O 2 -n 40 .../gcc.dg/darwin-sections.c` reports nothing (today one difference).

## Visible tests

- None before the cause is known.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
