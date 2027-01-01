# ir-exec-machine-code: the machine code of a function is compared with its IR

**Status:** open · **Fix complexity:** L · **Depends on:** ir-exec-aggregates · **Board:** no
**Plan:** [the plan](../plans/formal_checks.md)
**Hidden tests:** 0 files

## Goal

The interpreter stops after register allocation. What the backend makes of the IR (fusions, peepholes, branches, the literal pool) is only
checked by running programs.

## Steps

1. Run the function's code in an emulator as a library (the QEMU of the tests is too slow for one function at a time), with the inputs and
   the memory of the IR run.
2. Compare the same events: calls with their arguments, volatile accesses, the result and the memory at the return.
3. First integer code without calls, then calls, then the FPU.

## Done when

- Over `tests/ir_tests` at `-O2`, more than half of the functions are compared.
- A wrong condition code planted in the backend is reported with the function's name.

## Visible tests

- The planted mistakes.

## Hidden tests

- None.

## Not in this task

- Timing.
