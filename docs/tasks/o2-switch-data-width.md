# o2-switch-data-width: the data table of a switch uses 1 or 2 bytes an entry when the values fit

**Status:** open · **Fix complexity:** S · **Depends on:** none · **Board:** no
**Plan:** [1. Switch lowering](../plans/o2_size_and_speed_levers.md#1-switch-lowering)
**Hidden tests:** 0 files

## Goal

Six small values take 24 bytes of `.rodata` today; 6 are enough. gcc does not do this either.

## Steps

1. `source/opt/late/cfg/switch_to_data.c`: pick the width and the signedness from the minimum and maximum of all entries. Symbol entries
   stay at 4 bytes.
2. Keep both in `TCCIRSwitchValueTable`, and the table aligned to its entry.
3. `tcc_gen_machine_switch_load_mop` in `arm-thumb-emit.c`: `ldrb`/`ldrsb`/`ldrh`/`ldrsh` with the matching shift. The x86_64 back end
   reads the same table: change it too, or keep 4 bytes there.

## Done when

- `test_o2_targets.py -k o2-switch-data-width-`: `bytes` (today 24 bytes, wanted at most 8) and `halves` (today 24, wanted at most 12).
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_switch_cases.c](../../tests/ir_tests/o2_switch_cases.c) in `test_qemu.py`, at all levels. Passes today and must go on
  passing. Mistakes 6 to 9 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-switch-data-width` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- Tables the program declares itself.

## Notes

- The control of these targets is the narrow table written by hand and compiled by gcc, since gcc keeps 4 bytes for the switch.
