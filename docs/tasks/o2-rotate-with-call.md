# o2-rotate-with-call: a loop with a call is tested at the bottom

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** required
**Plan:** [A loop with a call is not rotated](../plans/perf/perf-loop-with-call-or-inlined-search-not-rotated.md)
**Hidden tests:** 0 files

## Goal

A loop that calls a function runs two branches a turn. In yasvi's `complete` session 14.4 M of 386.4 M instructions are such backward
branches.

## Steps

1. First gate, known: `rot_try_one` in `source/opt/ssa/loop/rotate.c` refuses a body with a call that returns, unless the check before the
   loop folds away (`rot_guard_provably_folds`). Without it `calls` is rotated and the guard still passes.
2. Find in the history why the gate is there (probably the copy of the test costs registers across the call), and admit the loops where
   the header has no more than a compare of values that are live anyway.
3. Second gate, for `two_exits`: `a[i].len` does not fuse into the load, and with two exits the gate on unfused addresses refuses it. Same
   rule as in [o2-rotate-multi-carried](o2-rotate-multi-carried.md): settle it there first if both are open.

## Tried without the board

Branch `perf/o2-rotate-trial`, two commits: first the gate on unfused addresses, then the gate on calls (header of one compare only).
Both together reach `calls` and `two_exits`.
- Executed instructions in QEMU over the `ir` corpus, on top of the other o2 tasks: about -1.35 M at -O1 and -0.90 M at -O2 for both
  commits. These are instructions, not cycles.
- 5000 fuzz seeds without a divergence, no new failure in the corpus.
- It contradicts what the board said before: `test_loop_header_dup_profitability` and `test_loop_header_dup_no_unconditional_back_edge`
  keep `search`, `dispatch` and `hd_find` tested at the top because the board measured the bottom test slower. Both fail on the branch.
  Measure these three first.
- Also to settle there: `test_licm_entry_header_hoists_narrow_param`, `test_pass_is_exercised[ssa:first_iter_exit]` and the unit test
  `test_ssa_rotate_after_licm_hoists_only_load`.

## Done when

- `test_o2_targets.py -k o2-rotate-with-call-`: `calls` and `two_exits` (today both loops end in `b.n`).
- Board: no benchmark slower.
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_loops_frames.c](../../tests/ir_tests/o2_loops_frames.c) in `test_qemu.py`, at all levels. Passes today and must go on
  passing. Mistakes 6 and 7 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-rotate-with-call` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- Scaled addresses of struct fields (`ldr [base, i, lsl #3]`).
