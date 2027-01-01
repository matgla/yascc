# kernel-gvn-param-pointee: a store through a parameter does not stop GVN from numbering the parameter

**Status:** open · **Fix complexity:** S · **Depends on:** none · **Board:** no
**Plan:** [the report](../plans/perf/gvn-param-mutated-counts-pointee-writes.md)
**Hidden tests:** 0 files

## Goal

`gvn_param_scan` sets the "mutated" bit of a parameter for `*p = x`, which writes the memory and not `p`. Expressions over `p` are then
computed again in other blocks.

## Steps

1. In `source/opt/ssa/scalar/gvn.c`, `gvn_param_scan`: set the bit only for `&p`, a direct write of `p`, and the static chain.
2. Check how STORE, STORE_INDEXED and the post-increment forms mark the destination as an address; post-increment does write `p`.

## Done when

- In `int f(int *p, int a) { int x = (int)p * 7; *p = a; if (a) x += (int)p * 7; return x; }` the product is computed once (today:
  `lsls`+`subs`, then `mla` again).
- The five checks at the end of the [o2 plan](../plans/o2_size_and_speed_levers.md#what-every-change-must-pass) pass.

## Visible tests

- Written first: a program in `test_qemu.py` for the results, and a check of the disassembly in `test_codegen_asm.py` as a strict xfail
  that gcc's code already passes.

## Hidden tests

- None.

## Not in this task

- The local cache's kill rule; it uses the precise signal already.
