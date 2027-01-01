# o2-switch-admission: more switches become tables: case ranges, and density by entry width

**Status:** open · **Fix complexity:** M · **Depends on:** o2-switch-tbb · **Board:** no
**Plan:** [1. Switch lowering](../plans/o2_size_and_speed_levers.md#1-switch-lowering)
**Hidden tests:** 0 files

## Goal

The limits of 50% density and a span of 65,536 fit a `tbh` table, but the entries have 4 bytes. And a case range is refused, although its
whole span could be filled in.

## Steps

1. `switch_can_use_jump_table` in `source/frontend/gen/stmt/switch.c`: allow `v1 != v2`, count the values a range covers, and fill its
   entries in `gcase_jump_table`. Compute the span in 64 bits.
2. Put a cap on the bytes of the table. The entry width is not known in the front end: assume 2 bytes, and measure what switches with many
   holes cost when the table ends up with 4.
3. Set the limits by measuring `.text` and cycles over the corpus, and write the numbers next to them.

## Done when

- `test_o2_targets.py -k o2-switch-admission-`: `ranges` (today: compares) and `half_dense` (today 524 bytes, wanted at most 400; gcc
  330).
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_switch_cases.c](../../tests/ir_tests/o2_switch_cases.c) in `test_qemu.py`, at all levels. Passes today and must go on
  passing. Mistakes 12, 13 and 14 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-switch-admission` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- `long long` operands: [o2-switch-int64](o2-switch-int64.md).

## Notes

- A table can be faster and larger than compares: for `ranges`, gcc uses 122 bytes and we use 86 today. Speed comes first here, but not
  without a cap.
