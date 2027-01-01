# ir-smt-refinement: loop-free functions are compared by a solver before and after a pass

**Status:** open · **Fix complexity:** L · **Depends on:** ir-rules-proofs · **Board:** no
**Plan:** [the plan](../plans/formal_checks.md)
**Hidden tests:** 0 files

## Goal

The interpreter tries some inputs. A solver covers all of them for a function without loops, the way Alive2 does.

## Steps

1. Translate the IR of a loop-free function to bit vectors, memory as an array of bytes with an undefined bit.
2. Ask for an input where the behaviour after the pass is not allowed by the one before. Give up after a few seconds.
3. Then loops unrolled to a bound.

## Done when

- Over `tests/ir_tests` the share of loop-free functions that get an answer is written in the plan.
- Two old miscompiles put back in are found.

## Visible tests

- The two old miscompiles.

## Hidden tests

- None.

## Not in this task

- Floating point.
