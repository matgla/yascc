# a64-selfhost-macos: the compiler builds itself on the Mac, and yasc runs on both

**Status:** open · **Fix complexity:** M · **Depends on:** a64-selfhost-linux, macos-linker, x86-yasc-pytests · **Board:** no
**Plan:** [step 11](../plans/arm64/11_selfhost.md)
**Hidden tests:** 0 files

## Goal

The last step of the plan.

## Steps

1. `configure` on macOS.
2. Stage 2 and 3.
3. The yasc tests, tutorials and examples on both hosts.
4. A section in `docs/native_build.md`.

## Done when

- Stage 2 and 3 are identical.
- The yasc tests pass on both hosts.
- The ARM and x86_64 corpora are identical, and the x86_64 gate is at its baseline.

## Visible tests

- The gates of the two hosts.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
