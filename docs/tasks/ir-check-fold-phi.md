# ir-check-fold-phi: `ssa:fold` leaves no phi that reads an undefined value

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the queue](../plans/queue_gcc_dg.md)
**Hidden tests:** 0 files

## Goal

The verifier reports "V3: phi T reads T' from block B, which nothing defines by then" after `ssa:fold` in eight files. All have the same
shape, so it is probably one cause: wrong code, or a dead edge whose operand nobody removed.

## Steps

1. Reduce `gcc.dg/pr125579.c` (two functions, the smallest) to a few lines.
2. Find out whether the block is still reachable. If it is not, the phi has to lose the operand when the edge goes; if it is, this is a
   miscompile and gets its own report with a program that prints a wrong result.
3. Fix it in `source/opt/ssa/scalar/fold.c` or the shared edge removal, then run the eight files.

## Done when

- `scripts/ir_check.py -O 2 -n 40` reports nothing for `pr102478`, `pr125579`, `pr49069`, `pr56494`, `pr68513`, `torture/pr103458`,
  `torture/pr92328` and `tree-ssa/pr107273-2` (all reported on 2027-01-01).
- The reduced program is in `test_ir_checks.py`.

## Visible tests

- The reduced program, failing in the verifier before the fix.

## Hidden tests

- None.

## Not in this task

- Alarms of other passes.
