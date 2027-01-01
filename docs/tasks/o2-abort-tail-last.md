# o2-abort-tail-last: merged `abort()` calls go to the end of the function

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [4. Branches, loops and frames](../plans/o2_size_and_speed_levers.md#4-branches-loops-and-frames)
**Hidden tests:** 0 files

## Goal

Several `if (...) abort();` share one call, but it stays where the first was. The first check jumps over it, and later ones branch
backwards, which `cbz`/`cbnz` cannot.

## Steps

1. `source/opt/late/cfg/abort_tail_merge.c` keeps one of the sites inline as the shared one. When there are at least two, make the shared
   one a block of its own behind the last instruction, and invert *every* check.
2. The layout passes after it must leave the block there, and the epilogue must not end up behind it as dead code.

## Done when

- `test_o2_targets.py -k o2-abort-tail-last-`: `checks` (today: two checks branch backwards, and the call is in the middle).
- `.text` over the corpus does not grow.
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_loops_frames.c](../../tests/ir_tests/o2_loops_frames.c) in `test_qemu.py`, at all levels. Passes today and must go on
  passing. Mistakes 11 and 12 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-abort-tail-last` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- Calls with arguments; the pass takes only calls without.

## Notes

- The pass works for every `noreturn` function without arguments. The guard uses one that ends in `longjmp`, so it can see which check
  fired.
