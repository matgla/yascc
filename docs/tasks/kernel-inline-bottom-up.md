# kernel-inline-bottom-up: a function is classified after its callees are expanded in it, and by what the call site gives

**Status:** open · **Fix complexity:** L · **Depends on:** kernel-inline-real-ops · **Board:** no
**Plan:** [the report](../plans/perf/kernel-componentiterator-marshalling-blocks-inlining.md)
**Hidden tests:** 0 files

## Goal

Inlining a predicate into a wrapper makes the wrapper too big to inline, so the call only moves (`access_ok` into `check`). And
`ComponentIterator.last` pays off exactly where its argument is a local of the caller, which the class made at the definition cannot say.

## Steps

1. Order the functions by the call graph; a wrapper's size is its own operations plus those of the callees it expanded.
2. Add one property of the call site: the argument is the address of a local that scalar replacement can take apart afterwards.
3. Repeat the two experiments of the reports (limit 64; 4,096 tokens) and keep what they won without what they lost.

## Done when

- `access_ok`'s read variant is inlined at its 9 sites and `check` stays inlinable.
- The path iterator family loses the 16,400 instructions of the experiment, and the sum over the kernel goes down.
- The five checks at the end of the [o2 plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Written first: a program in `test_qemu.py` for the results, and a check of the disassembly in `test_codegen_asm.py` as a strict xfail
  that gcc's code already passes.

## Hidden tests

- None.

## Not in this task

- Inlining across units.
