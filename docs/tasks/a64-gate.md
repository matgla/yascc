# a64-gate: `make test-aarch64` runs programs under QEMU and on the Pi

**Status:** open · **Fix complexity:** M · **Depends on:** a64-spike · **Board:** no
**Plan:** [step 2](../plans/arm64/02_test_gate.md)
**Hidden tests:** 0 files

## Goal

The gate exists before the backend, with a baseline that may only grow.

## Steps

1. `tcc_target.py`: aarch64 and a command that runs its programs; expect files by `lp64` before those by target.
2. `scripts/target_gate.py` out of `x86_64_gate.py`.
3. `scripts/rig_exec.py` for the shared Pi: its own directory, `nice`, two jobs, a memory limit, and it cleans up after itself.

## Done when

- Both targets of `make` run to the end and report 0 passes against an empty baseline, the QEMU one in under 2 minutes.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- A hundred small programs built by the Pi's gcc pass in the runner.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
