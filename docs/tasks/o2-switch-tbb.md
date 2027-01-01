# o2-switch-tbb: jump tables use `tbb` and `tbh`

**Status:** open · **Fix complexity:** L · **Depends on:** none · **Board:** no
**Plan:** [1. Switch lowering](../plans/o2_size_and_speed_levers.md#1-switch-lowering)
**Hidden tests:** 0 files

## Goal

The dispatch is 14 bytes and 4 bytes a case; `tbb` is 4 bytes and 1 byte a case. Six cases that call a function take 82 bytes against 40
in gcc.

## Steps

1. Pick the width from the rehearsal: every distance from the table to a case must fit 510 bytes for `tbb`, 131,070 for `tbh`, and be
   forward. Take `tcc_gen_machine_cbz_forward_ok` as the model, a bound that holds for the real pass: no pool flush and no inline asm in
   between, alignment pads counted.
2. Store the width in `TCCIRSwitchTable`, and use it in `tcc_gen_machine_switch_table_dry_run_size` and in the reserve before it in
   `source/ir/codegen.c`.
3. `tcc_gen_machine_switch_table_mop` (`arm-thumb-emit.c`): `th_tbb` from `thop_tbb.c`, the entries, and a pad byte after an odd number of
   them. Then the backpatch of the offsets in `codegen.c`.
4. An offset that does not fit at the backpatch is an internal error, never a cut-off value.

## Done when

- `test_o2_targets.py -k o2-switch-tbb-`: `calls` (today no `tbb`).
- `far_cases()` of the guard uses `tbh` or the 4-byte table at `-O2`, `near_limit()` compiles to something that runs: look at both in the
  disassembly.
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_switch_cases.c](../../tests/ir_tests/o2_switch_cases.c) in `test_qemu.py`, at all levels. Passes today and must go on
  passing. Mistakes 10 and 11 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-switch-tbb` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- More switches that become tables: [o2-switch-admission](o2-switch-admission.md).

## Notes

- `diff_olevels.py` is required here: the distance depends on everything between the table and the case.
