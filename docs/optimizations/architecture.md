# Optimization Architecture

The optimizer builds one SSA form per function and keeps it until register
allocation; `ra_resolve_phis` is the only way out of SSA. The directories of
`source/opt/` follow the stages:

| Stage | Entry point | Directory |
|-------|-------------|-----------|
| 1. Preparation before SSA | `tcc_ir_opt_run_function_pipeline` (`source/opt/function_pipeline.c`): `switch_head`, constant calls, `ssa_prep_group`, `sret_nrvo`, `sra`, `param_home_fwd`, `mem_init` | `pre_ssa/` |
| 2. SSA | `run_early_ssa_stage` (rotation, LICM, IV strength reduction, unrolling; only with a loop), then `tcc_ir_opt_run_ssa_stage` on the same SSA form | `ssa/` |
| 3. Fusion and cleanup after the SSA passes | `tcc_ir_opt_run_post_ssa_passes`: addressing modes, 64-bit halves, `SELECT`, store merging | `late/` |
| 4. Around register allocation | `source/ir/regalloc_entry.c`, `regalloc_scan.c`, `regalloc_phi.c`, `regalloc_post.c` | `ra/`, and `late/` for what runs after allocation (`tcc_ir_opt_post_ra_forward_diamond`) |

Shared by all stages: `ipa/` (whole-unit summaries), `analysis/`, `util/`,
`engine/` (pass tables and drivers) and `framework/` (the pass DSL).

At `-O0` no SSA pass runs; `run_o0_post_pipeline_passes` keeps the few passes
that `-O0` depends on.

## Which directory a pass belongs to

- `pre_ssa/`: it turns memory into values SSA can see, or needs the layout the
  frontend emitted.
- `ssa/`: it reads or edits the SSA form, or an SSA pass calls it. Some of these
  also run in stage 1 (`mem_inline`).
- `late/`: it makes a shape the target encodes in one instruction, or cleans up
  after such a pass.
- `ra/`: it needs the allocator's facts or repairs what phi lowering left.

A new file needs a line in the `Makefile` of its directory and in
`tests/selfhost/test_selfhost_compile.py`, then a run of
`python3 scripts/gen_unity.py`; one with a unit test also needs a line in
`tests/unit/arm/armv8m/Makefile`.

## Key Design Decisions

1. **Generator model**: Both engines use a generator table — a list of
   `(opcode, function)` pairs dispatched per instruction. This mirrors the
   thumb-2 opcode builder model and avoids per-pass instruction scans.

2. **Flag-gated passes**: Every pass has a `flag_offset` (a byte offset into
   `TCCState`) that gates it. The pipeline checks `*((unsigned char *)tcc_state
   + flag_offset)` before running each pass. This allows runtime disabling
   via `-fno-<flag>` or the `TCC_DISABLE_PASS` env var.

## File Map

| File | Role |
|------|------|
| `source/opt/engine/pipeline_table.c` | Table of the preparation passes (`ssa_prep_group`) |
| `source/opt/engine/pipeline_run.c` | Group/pipeline driver, requirement + invalidation handling |
| `source/opt/engine/ctx.c`, `run_gens.c` | Pre-SSA generator dispatch, `IROptCtx` |
| `source/opt/util/`, `source/opt/analysis/` | Shared optimizer utilities, DU chains, alias analysis |
| `source/ir/ssa.c` | SSA construction (phi placement) and renaming |
| `source/opt/ssa/engine/` | SSA generator dispatch, use-def chains, operand rewriting, stack resolution |
| `source/opt/ra/` | Pre-RA cleanup passes (const-branch fold, phi-const chain, incomplete-call repair) |
| `source/opt/ssa/include/ssa_opt.h` | SSA engine + pass declarations |
| `source/opt/ipa/` | Purity, write and noreturn summaries, dead statics |
| `source/opt/pre_ssa/*/*.c` | Passes before SSA |
| `source/opt/ssa/*/*.c` | Individual SSA passes |
| `source/opt/late/*/*.c` | Fusion and cleanup after the SSA passes |
| `source/ir/regalloc*.c` | Register allocation (`_entry`, `_scan`, `_phi`, `_post`) + SSA pipeline driver + post-RA |
| `source/opt/late/cfg/if_convert.c` | `SELECT` formation; diamond forwarding after allocation |
| `source/backend/arch/arm/ssa_opt_arm.c` | ARM-specific SSA generators (MLA, indexed mem) |
| `source/backend/arch/arm/thumb/arm-thumb-gen.c` | Codegen peepholes, branch optimization |
| `source/opt/include/opt.h` | Public optimization API |

## Disable Mechanisms

- **Compile flag**: `-fno-<flag>` (e.g. `-fno-const-prop`)
- **Env var**: `TCC_DISABLE_PASS=<pass_name>` (e.g. `TCC_DISABLE_PASS=ssa:branch`)
- **Level**: Lower optimization levels skip entire groups
