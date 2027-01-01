# o2-unused-frame: a function does not allocate a frame it never uses

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [4. Branches, loops and frames](../plans/o2_size_and_speed_levers.md#4-branches-loops-and-frames)
**Hidden tests:** 0 files

## Goal

43 of the functions in `tests/ir_tests` that call nothing have `sub sp` and `add sp` with no access in between. That is two instructions a
call, and often a `push` more.

## Steps

1. The likely cause: the first dry pass records scratch registers it had to save (`dry_insn_saves` in `source/ir/codegen.c`), and room for
   them (`scratch_save_size`) is reserved after it. The real pass then finds a free register. Confirm it on both targets before changing
   anything.
2. Take the reservation back when the rehearsal made no use of it. The offsets of everything else in the frame change with it, so the
   rehearsal has to run with the final frame.
3. Count again over the corpus. Some of the 43 are functions with computed `goto`, which may have another cause.

## Done when

- `test_o2_targets.py -k o2-unused-frame-`: `sign64` and `bsearch` (today `sub sp, #12`).
- Fewer than 43 functions in the corpus, with the number in the commit.
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_loops_frames.c](../../tests/ir_tests/o2_loops_frames.c) in `test_qemu.py`, at all levels. Passes today and must go on
  passing. Mistakes 13 and 14 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-unused-frame` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- Making frames smaller that are used.
