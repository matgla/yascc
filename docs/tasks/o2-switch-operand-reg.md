# o2-switch-operand-reg: a switch does not force its operand into a callee-saved register

**Status:** open · **Fix complexity:** S · **Depends on:** none · **Board:** no
**Plan:** [1. Switch lowering](../plans/o2_size_and_speed_levers.md#1-switch-lowering)
**Hidden tests:** 0 files

## Goal

Every dense switch starts with `push {r4, lr}; mov r4, r0`, also when nothing reads the operand afterwards. Without it, a switch in a leaf
function needs no frame.

## Steps

1. `source/ir/regalloc.c`, "Switch crossing" in `ra_build_intervals`: the dispatch writes r12 and nothing else, but a value live across it
   is marked `crosses_call`, which bans r0 to r3 as well. Ban r12 only.
2. `ra_has_switch_in_range` counts an interval that ends *at* the dispatch, and so the operand itself. That is needed for a value read at
   a backward target (see its comment), not for the operand of a dispatch that reads it before r12 is written.
3. Check every place that reads `crosses_call` for switches in `regalloc_phi.c`, `regalloc_post.c` and `regalloc_scan.c`: coalescing must
   not bring a banned value back into r12.

## Done when

- `test_o2_targets.py -k o2-switch-operand-reg-`: `stores` (today: `push {r4, lr}`).
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_switch_cases.c](../../tests/ir_tests/o2_switch_cases.c) in `test_qemu.py`, at all levels. Passes today and must go on
  passing. Mistakes 1 and 2 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-switch-operand-reg` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- The width of the table: [o2-switch-tbb](o2-switch-tbb.md).

## Notes

- Cause confirmed by experiment: with the rule taken out, the target is reached, and `o2_switch_cases` fails at `-O1`, `-O2` and `-Os`,
  because a live value sits in r12. So the guard sees the real bug, not only the mutants.
- `tbb`/`tbh` do not write r12. Once [o2-switch-tbb](o2-switch-tbb.md) is done the ban is needed only for 4-byte tables and `SWITCH_LOAD`.
