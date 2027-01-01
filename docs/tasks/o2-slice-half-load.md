# o2-slice-half-load: half of a 64-bit value in memory is loaded as 32 bits

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [yasc slice member copies](../plans/perf/perf-yasc-slice-member-copies.md)
**Hidden tests:** 0 files

## Goal

`a[i].len` of a slice of slices loads pointer and length with `ldrd` and then copies the half. It is not special to yasc:
`(unsigned)(p[i] >> 32)` in C does the same.

## Steps

1. On the IR: a 64-bit `LOAD` or `LOAD_INDEXED` whose only use is `SHR #32` narrowed to 32 bits, or a narrowing copy, becomes a 32-bit
   load at offset 4 or 0. `source/opt/late/fusion/shift64_dead_half.c` already knows how to tell that only one half is read.
2. Not for volatile. No store may come between the load and the place where it ends up; leave it where it is.
3. The copy `mov r8, r7` after it should go away with that. If it does not, it is a second step in the allocator.

## Done when

- `test_o2_targets.py -k o2-slice-half-load-`: `c_high_word` and `slice_len` (today `ldrd`).
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_loops_frames.c](../../tests/ir_tests/o2_loops_frames.c) in `test_qemu.py`, at all levels. Passes today and must go on
  passing. Mistakes 9 and 10 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-slice-half-load` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- Members of a slice parameter that are copied in the outer loop (`count` in the report).
