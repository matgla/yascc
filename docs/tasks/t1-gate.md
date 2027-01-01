# t1-gate: a gate counts what compiles and runs for Cortex-M23

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/thumb1_baseline_target.md)
**Hidden tests:** 0 files

## Goal

Of 599 programs, 599 stop in `thop_emit`. A gate like the one for x86_64 shows each step of the port.

## Steps

1. `pytest --target=` gets the two profiles; find a QEMU machine for them (`mps2-an505` is a Cortex-M33; `microbit` is ARMv6-M).
2. A baseline file that may only grow, and a histogram of the first instruction that fails.
3. A check that no T32-only instruction is in an object: disassemble with the matching `-march`.

## Done when

- `make test-thumb1` runs and prints the histogram.
- Code for ARMv8-M Mainline is identical over the corpus.

## Visible tests

- The gate.

## Hidden tests

- None.

## Not in this task

- Any code generation.
