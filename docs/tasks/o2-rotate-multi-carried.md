# o2-rotate-multi-carried: a loop with two values summed from one array is tested at the bottom

**Status:** open · **Fix complexity:** S · **Depends on:** none · **Board:** required
**Plan:** [4. Branches, loops and frames](../plans/o2_size_and_speed_levers.md#4-branches-loops-and-frames)
**Hidden tests:** 0 files

## Goal

`s += p[i]; t ^= p[i]` runs `cmp; bcs` at the top and `b` at the end in every turn. With one value the loop is rotated.

## Steps

1. The cause is known: `rot_try_one` in `source/opt/ssa/loop/rotate.c` refuses a loop with an address that will not fuse, an empty header
   prefix and a body without branches (`h_prefix_cost == 0 && ...`). Here the address is used twice, so it does not fuse. With that gate
   taken out the target is reached and the guard still passes.
2. The gate came from cycle measurements on the RP2350. Measure this loop with and without it on the board, and then the `ir` suite.
3. Narrow the gate to what the measurement shows, e.g. admit an address that is used several times but loaded once.

## Done when

- `test_o2_targets.py -k o2-rotate-multi-carried-`: `sum_xor` (today the loop ends in `b.n`).
- Board: no benchmark slower. Rotating every loop cost +16,418 cycles in the old pass.
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_loops_frames.c](../../tests/ir_tests/o2_loops_frames.c) in `test_qemu.py`, at all levels. Passes today and must go on
  passing. Mistakes 6, 7 and 8 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-rotate-multi-carried` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- Loops with a call: [o2-rotate-with-call](o2-rotate-with-call.md).
