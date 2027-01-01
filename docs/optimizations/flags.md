# Optimization flags

The flags are `unsigned char` fields of `TCCState` (`source/include/tcc.h`). A pass reads its flag in the pass tables
(`source/opt/engine/pipeline_table.c`, `source/opt/ssa/engine/driver.c`) or in its own code.

## Command line

| Flag | Option | Default | Description |
|---|---|---|---|
| `opt_dce` | `-fdce` / `-fno-dce` | O1+ | Dead code elimination |
| `opt_const_prop` | `-fconst-prop` / `-fno-const-prop` | O1+ | Constant propagation |
| `opt_copy_prop` | `-fcopy-prop` / `-fno-copy-prop` | O1+ | Copy propagation |
| `opt_cse` | `-fcse` / `-fno-cse` | O1+ | Common subexpression elimination (accepted; no pass reads it) |
| `opt_bool_idempotent` | `-fbool-idempotent` / `-fno-bool-idempotent` | O1+ | Boolean idempotent simplification |
| `opt_bool_simplify` | `-fbool-simplify` / `-fno-bool-simplify` | O1+ | Boolean expression simplification (accepted; no pass reads it) |
| `opt_store_load_fwd` | `-fstore-load-fwd` / `-fno-store-load-fwd` | O1+ | Store-load forwarding |
| `opt_redundant_store` | `-fredundant-store-elim` / `-fno-redundant-store-elim` | O1+ | Redundant store elimination |
| `opt_dead_store` | `-fdead-store-elim` / `-fno-dead-store-elim` | O1+ | Dead store elimination |
| `opt_fp_offset_cache` | `-ffp-offset-cache` / `-fno-fp-offset-cache` | O1+ | Frame pointer offset caching (accepted; no pass reads it) |
| `opt_indexed_memory` | `-findexed-memory` / `-fno-indexed-memory` | O1+ | Indexed load/store fusion |
| `opt_disp_fusion` | `-fdisp-fusion` / `-fno-disp-fusion` | O1+ | ADD+LOAD/STORE → displacement addressing |
| `opt_lea_fold` | `-flea-fold` / `-fno-lea-fold` | O1+ | LEA Addr[StackLoc]+deref → direct stack slot |
| `opt_mla_fusion` | `-fmla-fusion` / `-fno-mla-fusion` | O1+ | Multiply-accumulate fusion |
| `fp_contract` | `-ffp-contract=off\|on\|fast` (default `on`), `#pragma STDC FP_CONTRACT` | O1+ | Float product + add/sub -> `vfma`/`vfms`/`vfnms.f32`, one rounding; `on`: within one expression only; FPv4/FPv5 FPU, not `-mfloat-abi=soft`; defines `__ARM_FEATURE_FMA` |
| `opt_stack_addr_cse` | `-fstack-addr-cse` / `-fno-stack-addr-cse` | O1+ | Stack address CSE |
| `opt_licm` | `-flicm` / `-fno-licm` | O2 | Loop-invariant code motion |
| `opt_strength_red` | `-fstrength-reduce` / `-fno-strength-reduce` | O1+ | Strength reduction for multiply (accepted; no pass reads it) |
| `opt_iv_strength_red` | `-fiv-strength-red` / `-fno-iv-strength-red` | O1+ | IV strength reduction for array access |
| `opt_loop_unroll` | `-floop-unroll` / `-fno-loop-unroll` | O2 | Full unroll small constant-trip loops (innermost nested loops too, up to 8 trips, not at -Os) |
| `opt_reroll` | `-freroll-blocks` / `-fno-reroll-blocks` | O2 | Re-roll identical consecutive blocks |
| `opt_unroll_loops` | `-funroll-loops` / `-fno-unroll-loops` | O2 (x86_64) | Partial unroll of small runtime-trip loops ([loop_unroll_partial.md](loop_unroll_partial.md)); needs `opt_loop_unroll` |
| `opt_vrp` | `-fvrp` / `-fno-vrp` | O1+ | Value range propagation |
| `opt_wrapv` | `-fwrapv` / `-fno-strict-overflow` | off | Signed overflow wraps: ssa:vrp assumes nothing about it ([value_range_analysis.md](value_range_analysis.md)) |
| `opt_float_narrow` | `-ffloat-narrow` / `-fno-float-narrow` | O1+ | Narrow double→float when safe (accepted; no pass reads it) |
| `opt_jump_threading` | `-fjump-threading` / `-fno-jump-threading` | O1+ | Jump threading optimization |
| `opt_inline_functions` | `-finline-functions` / `-fno-inline-functions` | O2 | Auto-inline small functions |
| `opt_inline_small` | `-finline-small-functions` / `-fno-inline-small-functions` | O1+ | Auto-inline tiny functions |
| `opt_ipc` | `-fipc` / `-fno-ipc` | O2 | Interprocedural constant propagation |

## Turning one pass off

```bash
TCC_DISABLE_PASS=ssa:branch armv8m-yasc -O2 -c x.c
```

The name is the string in the pass tables or in the call of `tcc_ir_opt_pass_disabled`: `ssa:...`, `ra:...`, `codegen:...`, or a plain name
such as `known_bits` (the known bits inside `ssa:vrp`). Which passes run, and in what order: [ssa_passes.md](ssa_passes.md) and
[architecture.md](architecture.md).
