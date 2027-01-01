# yasos-stack-margins: the stack margins of YasOS come from the tool

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the open items](../static_analysis_todo.md)
**Hidden tests:** 0 files

## Goal

`stack_needed` of each `RankedMutex` (`fs_lock.zig`, `ext4fs.zig`, the page pool) is a number written by hand. Too small means a crash on
the board. This is work in the YasOS tree with our tool.

## Steps

1. Build the kernel's C and the apps with `-fstack-usage -fcallgraph-info`.
2. `scripts/stack_usage.py -e <functions that take the lock>` for each mutex; give assembly members (`__aeabi_ldivmod`, `memcpy`,
   `setjmp`, `vfork`) and the FP libraries a `--budget`.
3. A CI step with `--limit`.

## Done when

- Each margin has the command that produced it beside it.
- CI fails when a function grows past a margin.
- `make test` passes; a file that compiled before still compiles, unless the goal says otherwise.

## Visible tests

- The unit test of `stack_usage.py`.

## Hidden tests

- None.

## Not in this task

- Indirect calls the tool cannot follow; list them.
