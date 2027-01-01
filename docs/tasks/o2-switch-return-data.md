# o2-switch-return-data: `return K` in every case becomes a load from a table

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [1. Switch lowering](../plans/o2_size_and_speed_levers.md#1-switch-lowering)
**Hidden tests:** 0 files

## Goal

The same switch costs 25 instructions written with `return K` and 11 with `r = K; break`, because `switch_to_data` knows only the second
form.

## Steps

1. `source/opt/late/cfg/switch_to_data.c`: accept a case body that is `RETURNVALUE #const`, beside `ASSIGN dst <- const; JMP merge`.
2. Emit `SWITCH_LOAD T; RETURNVALUE T`. `SWITCH_LOAD` falls through, and the slot after `SWITCH_TABLE` may hold the default body: move
   that body to a freed case slot and point the range check at it.
3. Leave the switch alone when one case is not a constant, or when a case body has another way in.

## Done when

- `test_o2_targets.py -k o2-switch-return-data-`: `six` (today: 25 instructions and a jump table; wanted: a load, at most 12
  instructions).
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_switch_cases.c](../../tests/ir_tests/o2_switch_cases.c) in `test_qemu.py`, at all levels. Passes today and must go on
  passing. Mistakes 3, 4 and 5 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-switch-return-data` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- Entries narrower than 4 bytes: [o2-switch-data-width](o2-switch-data-width.md).
- A switch with some constant and some other cases.
