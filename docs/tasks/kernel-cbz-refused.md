# kernel-cbz-refused: `cbz` is used where the target is two instructions ahead

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the report](../plans/perf/kernel-mem-eql-outlined-generic-equality.md)
**Hidden tests:** 0 files

## Goal

`cmp r1, #0; beq` stays where `cbz r1` fits: `tcc_gen_machine_cbz_forward_ok` counts the worst shrink of the code in between and gets a
negative distance. Seen in `mem_eql` and in the page scan of `reserve_pages`.

## Steps

1. Reduce one case to C. The two in the reports were explained from the IR and not instrumented.
2. In `arm-thumb-call.c`, `tcc_gen_machine_cbz_forward_ok`: use the sizes that the rehearsal pass fixed instead of the largest possible
   shrink.
3. Keep the check of the last pass: a `cbz` that does not reach is an error there, not wrong code.

## Done when

- The reduced case uses `cbz`.
- No object of the corpus grows.
- The five checks at the end of the [o2 plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Written first: a program in `test_qemu.py` for the results, and a check of the disassembly in `test_codegen_asm.py` as a strict xfail
  that gcc's code already passes.

## Hidden tests

- None.

## Not in this task

- `cbnz` after a flag-setting instruction.
