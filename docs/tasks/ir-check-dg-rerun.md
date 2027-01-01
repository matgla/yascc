# ir-check-dg-rerun: the queue of gcc.dg alarms is from today's compiler

**Status:** open · **Fix complexity:** S · **Depends on:** ir-check-fold-phi, ir-check-phi-simplify, ir-check-section-anchors · **Board:** no
**Plan:** [the queue](../plans/queue_gcc_dg.md)
**Hidden tests:** 0 files

## Goal

The full run is from 2026-12-02. On 2027-01-01 only the 65 files named then were run again; 14 alarms in them are open. Whether the other
7,500 files are still quiet after the change to one SSA pipeline is not known.

## Steps

1. Run `scripts/ir_check.py -O 2 -n 40` over all of `gcc.dg` (7,573 files; use `--shard`).
2. Each new alarm is a report in `docs/bugs`, a fix of the tool, or a line in `ir_check_known.txt`.
3. With nothing left, delete the file and its links.

## Done when

- The queue is empty, and the date of the full run is in [ir_checks.md](../ir_checks.md).

## Visible tests

- None.

## Hidden tests

- None.

## Not in this task

- `-O1` and `-Os`, unless `-O2` is clean.
