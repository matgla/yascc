# ir-check-phi-simplify: `ssa:phi_simplify` leaves no use of an undefined value

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the queue](../plans/queue_gcc_dg.md)
**Hidden tests:** 0 files

## Goal

After `ssa:phi_simplify` an instruction reads a temp that nothing before it defines, in five files: `tree-ssa/split-path-4.c` (`powi_cost`),
`vect/bb-slp-63.c` (`h`), `ipa/ipa-sra-30.c` and `ipa/ipa-sra-31.c` (`kill`), and `tree-ssa/ssa-pre-18.c` (`bar`).

## Steps

1. Reduce `tree-ssa/ssa-pre-18.c`; its `RETURNVALUE` is the reader.
2. Look at `source/opt/ssa/cfg/phi.c`: a phi replaced by an operand that does not dominate all its uses, or an operand that is undefined
   in C. The second is allowed, and then the verifier has to know it.
3. Fix the pass or the verifier, with the reduced program as the test.

## Done when

- `scripts/ir_check.py -O 2 -n 40` reports nothing for the five files (reported on 2027-01-01).

## Visible tests

- The reduced program in `test_ir_checks.py`.

## Hidden tests

- None.

## Not in this task

- Alarms of other passes.
