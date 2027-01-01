# o2-thread-inlined-bool: the 0/1 of an inlined predicate is not built and tested again

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [The bool of an inlined predicate is not threaded](../plans/perf/perf-inlined-bool-not-threaded.md)
**Hidden tests:** 0 files

## Goal

After inlining `ident(c)` into a condition, each path sets a register to 0 or 1 and a shared `cbz` tests it, though each path knows where
it goes.

## Steps

1. The pass for this exists: `source/opt/ra/branch_thread.c`. Run the target's source with `TCC_BT_DEBUG=1 TCC_BT_STATS=1`: it sees the
   join and knows the value on both edges (a compare's result and the constant 1), but decides one of four edges and threads none.
2. Find the rule that stops it. The likely one is the cost rule for edges that fall through, which wants the join or its constant move to
   go away.
3. The edge with the compare's result becomes the branch itself; the edge with the constant goes straight to its target.

## Done when

- `test_o2_targets.py -k o2-thread-inlined-bool-`: `ident` (today `moveq`/`movne` and `movs #1` in the loop).
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_select.c](../../tests/ir_tests/o2_select.c) in `test_qemu.py`, at all levels. Passes today and must go on passing. Mistakes
  12, 13 and 14 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-thread-inlined-bool` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- Joining the compares of one range: [o2-range-test](o2-range-test.md).
