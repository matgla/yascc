# Architecture

How YasCC differs from the TinyCC it was forked from, and where things live in
the tree. The optimizer has its own page:
[optimizations/architecture.md](optimizations/architecture.md).

## Differences from TinyCC

### Target Architecture

Original TCC targets x86/x86_64/aarch64/riscv64 on desktop/server OSes.
This fork targets **ARMv8-M** microcontrollers (Cortex-M33, Cortex-M23, etc.)
with the Thumb-2 instruction set. A native x86_64 Linux target uses the same IR
and optimizer ([plan and state](plans/x86_64_target.md)).

### Custom IR (Intermediate Representation)

The original TCC uses a simple, direct translation to machine code. This fork
introduces a **three-address code IR** with explicit register operands, enabling
a separate front-end and back-end, and an SSA form built on top of it.
Public interface: `source/ir/tccir.h`; construction in `source/ir/gen/`.

### Optimizer

Upstream TCC does not optimize. This fork carries a full optimizer under
`source/opt/`, driven by a pass pipeline table (`source/opt/engine/`) with three
phases — preparation before SSA (`opt/pre_ssa/`), SSA passes (`opt/ssa/`) and
target-shape fusion after it (`opt/late/`) — plus alias and def-use analysis, pre/post-RA passes, and a declarative pass DSL
(`opt/framework/`). `-O1` does scalar cleanup, ARM addressing-mode fusion,
constant/range propagation, loop rotation and light inlining; `-O2` adds the
heavy tier (loop unrolling, IV strength reduction, LICM, re-rolling, MUL+ADD→MLA
fusion, interprocedural constant propagation, full small-function inlining).

### Register Allocation

An **SSA register allocator** (`source/ir/regalloc.c`, parameterized by
`RegAllocTarget`) with a linear-scan core (`source/machine/tccls.c`) performs
liveness analysis and assigns physical registers, including the VFP bank. The
original TCC uses a simpler approach without liveness analysis.

### Code Generation

Instead of x86 code generation, this fork generates **Thumb-2 machine code**
via `source/backend/arch/arm/thumb/`: `arm-thumb-gen.c` drives the per-opcode
`thop_*.c` encoders (ALU, memory, branch, DSP, coprocessor, VFP, exclusive
access, …), which walk instruction variants narrow→wide and pick the first
whose constraints hold. Covers the ARMv8-M instruction set including DSP
extensions.

### Floating Point

Hardware floating point is supported: VFP single-precision codegen, the full
AAPCS-VFP hard-float ABI, and inline RP2350 DCP sequences for `double`.
Flags, coverage and limits: [float ABI and FP libraries](guides/float_abi_and_fp_libs.md).

### Library Mode

Can be used as `libtcc.a` for **JIT compilation** in host applications.

### ARM-Specific Features

- ARM Procedure Call Standard (AAPCS/AAPCS-VFP) support
- ARMv8-M EABI helper functions
- ARM assembler parser for inline assembly
- ARM-specific ELF linking (`source/backend/arch/arm/arm-link.c`)

### YAFF Output for YasOS

Besides ELF, the linker emits **YAFF** (`source/obj/tccyaff.c`), a flat
position-independent module format for the YasOS loader, selected with
`-Wl,-oformat=yaff` (executables and shared libraries alike). The YasOS target
also defaults to PIC with text/data separation, shared read-only `.rodata`, and
SB-relative GOT addressing — `-no-share-rodata` and `-mno-sb-relative-got` opt
back out.

### Self-Hosting on Target

The compiler builds for ARMv8-M itself and runs on-device under YasOS, so the
same sources produce both the host cross compiler and an on-target compiler
(`tests/selfhost/`).

### Runtime Library

Includes a custom runtime library (`libtcc1`) with ARM EABI helpers in
`lib/armeabi.c` and `lib/armv8m_eabi.c`.

## Source tree

All compiler code lives under `source/`, one directory per module. Each module
owns its headers, carries its own `Makefile` and builds to its own static
library; the top-level `Makefile` links them into `armv8m-yasc`. The repo root
holds only build inputs, generated headers and project metadata.

```
.
├── source/                  # Compiler sources (one module per directory)
│   ├── include/             # tcc.h (umbrella header), tcctypes.h
│   ├── driver/              # tcc.c (CLI), libtcc.c (TCCState/options/driver), tcctools.c
│   ├── frontend/            # tccpp.c (preprocessor), tccasm.c (GAS asm), svalue.c
│   │   └── gen/             # Parser, type checker, IR emission (the former tccgen.c)
│   ├── ir/                  # Target-independent IR
│   │   ├── tccir.h          # Public IR interface (opcodes, builder)
│   │   ├── gen/             # IR construction (arith, control, float, params, vla, ...)
│   │   ├── cfg.c ssa.c      # CFG and SSA form
│   │   ├── codegen.c        # Two-pass dispatch (dry-run + real-run) to backend _mop handlers
│   │   ├── regalloc.c       # SSA register allocator (parameterized by RegAllocTarget)
│   │   └── vreg.c stack.c   # Virtual registers, stack frame layout
│   ├── opt/                 # Optimizer
│   │   ├── engine/          # Pass registry, pipeline table, pass timing
│   │   ├── ipa/             # Whole-unit summaries (purity, writes, noreturn, dead statics)
│   │   ├── pre_ssa/         # Preparation before SSA (cfg, dce, memory, scalar)
│   │   ├── ssa/             # SSA passes (cfg, dce, loop, memory, scalar, string)
│   │   ├── late/            # Fusion and cleanup after SSA (cfg, dce, fusion, memory, scalar)
│   │   ├── analysis/        # Alias analysis, def-use chains, memory SSA
│   │   ├── ra/              # Pre/post register-allocation passes
│   │   └── framework/       # Declarative pass DSL
│   ├── machine/             # Backend boundary: tccls.c (linear scan), tccmachine.c, tccabi.h
│   ├── backend/
│   │   ├── arch/arm/        # arm.c, arm_aapcs.c, arm-link.c, arm_regalloc.c, ssa_opt_arm.c
│   │   │   └── thumb/       # arm-thumb-gen.c, arm-thumb-asm.c, thop_*.c encoders
│   │   ├── arch/x86_64/     # Native x86_64 backend
│   │   ├── arch/fpu/        # FPU capability descriptions
│   │   └── generators/      # Target-independent generator helpers
│   ├── obj/                 # tccelf.c, tccld.c, tccyaff.c (YAFF), tccdbg.c (DWARF/STABS)
│   ├── support/             # tccdebug.c (gdb printers), logging, debug-env knobs
│   ├── memory/              # vector.c, unique_ptr.c, container headers
│   └── utils/               # Header-only helpers
│
├── lib/                     # Runtime library sources (libtcc1)
│   ├── libtcc1.c            # Core runtime functions
│   ├── armeabi.c            # ARM EABI helpers
│   ├── armv8m_eabi.c        # ARMv8-M EABI specific
│   ├── builtin.c            # Freestanding builtin fallbacks
│   └── fp/                  # Floating point libraries (lib/fp/README.md)
├── include/                 # Headers shipped with the compiler
│
├── tests/
│   ├── ir_tests/            # Primary suite: compile + run under QEMU (pytest)
│   ├── unit/                # Host unit tests for individual passes (make ut)
│   ├── thumb/armv8m/        # Thumb-2 encoder tests
│   ├── frontend/ linker/    # Per-subsystem pytest suites
│   ├── debug/ runtime/      #  "
│   ├── selfhost/            # The compiler compiling itself
│   ├── gcctestsuite/        # GCC torture tests (fetched on demand)
│   ├── benchmarks/          # Performance, code size, FP conformance
│   ├── fuzz/                # Fuzzing and divergence triage
│   └── tests2/ pp/          # Upstream legacy suites
│
├── scripts/                 # Bisect, reduce, disassembly diff, container runner
├── metrics/                 # Code size / performance tracking, Grafana dashboards
├── docs/                    # Documentation (index: docs/README.md)
│
├── configure                # Configuration script
├── Makefile                 # Top-level build rules (module Makefiles under source/*)
├── config.h / config.mak    # Generated configuration
└── tcc-doc.texi             # Texinfo documentation source
```
