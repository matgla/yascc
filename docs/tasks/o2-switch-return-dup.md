# o2-switch-return-dup: a case that ends in `return` returns by itself

**Status:** open · **Fix complexity:** M · **Depends on:** o2-switch-operand-reg · **Board:** no
**Plan:** [1. Switch lowering](../plans/o2_size_and_speed_levers.md#1-switch-lowering)
**Hidden tests:** 0 files

## Goal

Each `return` in a switch branches to one shared epilogue. Where the epilogue is a single `bx lr` or `pop {..., pc}`, a copy of it is as
short as the branch and saves a taken one.

## Steps

1. Find where a `RETURNVALUE` turns into a jump to the epilogue in `source/ir/codegen.c` (`can_narrow_epilogue_branch` sizes the same
   jump).
2. Emit the epilogue there instead when it is one 16-bit instruction. The rehearsal must make the same choice, and unwind and debug line
   data must stay right.

## Done when

- `test_o2_targets.py -k o2-switch-return-dup-`: `exprs` (today: five `b.n` to the `pop`).
- `.text` over the corpus does not grow.
- The five checks at the end of the [plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Results: [o2_switch_cases.c](../../tests/ir_tests/o2_switch_cases.c) in `test_qemu.py`, at all levels. Passes today and must go on
  passing. Mistakes 17 in it are the ones this task can make.
- Code: the target above in [test_o2_targets.py](../../tests/ir_tests/test_o2_targets.py), a strict xfail today. The last commit adds
  `o2-switch-return-dup` to `DONE` there.

## Hidden tests

- None.

## Not in this task

- Epilogues of more than one instruction.
- Tail calls.
