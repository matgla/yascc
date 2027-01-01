# kernel-battery-rerun: the kernel reports say what today's compiler does

**Status:** open · **Fix complexity:** S · **Depends on:** none · **Board:** no
**Plan:** [the index](../plans/perf/kernel-bottlenecks-2026-10-12.md)
**Hidden tests:** 0 files

## Goal

The reports `kernel-*.md` were measured on 2026-10-12 to 2026-10-14. At least two of their items no longer show in small programs (see
Notes). After this task each report lists only what is still there.

## Steps

1. Run the paired kernel comparison of the YasOS tree as the index describes it, with the same kernel C file, so the numbers compare.
2. For each item under "What remains" in a report: look at the function in the new kernel and write the new count, or delete the item.
3. Delete reports with nothing left, and their rows in the index.
4. Delete the tasks here whose item is gone; correct the sizes named in the others.
5. Measure the two loops the index names without a report (`get_free_fd`, 39.7 against 22.5 instructions a turn; the slice getter in
   `gen_vcall`) and file or drop them.

## Done when

- Every number in the open kernel reports carries a date of this run.
- No report and no task describes waste that the kernel does not have.

## Visible tests

- None; nothing of the compiler changes.

## Hidden tests

- None.

## Not in this task

- Fixing any of it.

## Notes

Gone on 2027-01-01 in small programs at `-O2`: `lsl #3` beside an `add` before two loads, and stores to `align(1)` words through an extra `add`
(both `kernel-template-replay-...`). In the kernel itself this is not checked. The release path of `kheap_unlock` has changed too; its report
says how. `repro/kernel-u64-zero-high-shift.c` does not compile with the `zig.h` of zig 0.15.2; it needs the one of the kernel's zig.
