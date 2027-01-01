# o2-fill-loop: a fill loop does not load its constant in every turn

**Status:** open · **Fix complexity:** S · **Depends on:** none · **Board:** no
**Plan:** [3. Idioms](../plans/o2_size_and_speed_levers.md#3-idioms)
**Hidden tests:** 0 files

## Goal

`for (i) p[i] = 0` has `movs r3, #0` inside the loop. gcc calls `memset`.

## Steps

1. Find out which step puts the constant in the loop: it is an immediate operand of the `STORE_INDEXED`, and the back end loads it each
   time. `source/opt/ra/licm_late.c` is the place that hoists what shows up so late.
2. Hoist it when a register is free over the whole loop, and not otherwise: see "Hoist pool constants" under "Measured and rejected" in
   the plan.
3. Calling `memset` is a second step with its own measurement: it pays only from some length on, and a freestanding build may not have it.

## Done when

- `test_o2_targets.py -k o2-fill-loop-`: `zero` (today `movs r3, #0` in the loop).
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_loops_frames.c](../../tests/ir_tests/o2_loops_frames.c) in `test_qemu.py`, at all levels. Passes today and must go on
  passing. Mistakes 1 to 5 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-fill-loop` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- Copy loops.
- Unrolling.
