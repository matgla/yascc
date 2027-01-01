# Tasks: features and redesigns, one file each

A bug has a report in [docs/bugs](../bugs/README.md); a change that is planned has a task here. A task says what has to be true
afterwards, not only what to write, and it is small enough for one branch. The reasons and the measurements stay in the plan it links to.

`scripts/bugdesk_tasks.py` works with them: `list`, `show NAME`, `check` (this format), `bench NAME` (makes the bench task),
`grade NAME [--tree DIR]` (hidden tests and suite on a tree), `run NAME` (a local model does it, up to the review), and without a
command a screen of all of it.

## Open tasks

All planned work that is concrete enough to start, 146 tasks. What still needs a decision is under [Not tasks yet](#not-tasks-yet), and bugs
are in [docs/bugs](../bugs/README.md). `scripts/bugdesk_tasks.py list` prints them in an order in which they can be done.

Good first ones: `o2-switch-operand-reg` (small, its cause is confirmed, and every switch gains), `kernel-gvn-param-pointee` (small, one
function) and `ir-check-fold-phi` (eight alarms that may be wrong code).

The first four groups are the open steps of [o2_size_and_speed_levers.md](../plans/o2_size_and_speed_levers.md) and the yasvi findings in
[perf/](../plans/perf/README.md). Their tests are in the tree already, see [Target tests](#target-tests).

### Switch

- [o2-switch-operand-reg](o2-switch-operand-reg.md): a switch does not force its operand into a callee-saved register
- [o2-switch-return-data](o2-switch-return-data.md): `return K` in every case becomes a load from a table
- [o2-switch-data-width](o2-switch-data-width.md): the data table of a switch uses 1 or 2 bytes an entry when the values fit
- [o2-switch-tbb](o2-switch-tbb.md): jump tables use `tbb` and `tbh`
- [o2-switch-admission](o2-switch-admission.md): more switches become tables: case ranges, and density by entry width
- [o2-switch-int64](o2-switch-int64.md): a `long long` switch whose cases fit in 32 bits uses a table
- [o2-switch-return-dup](o2-switch-return-dup.md): a case that ends in `return` returns by itself

### 64-bit integers

- [o2-cmp64-scratch](o2-cmp64-scratch.md): a 64-bit compare does not save a register for its scratch
- [o2-neg64](o2-neg64.md): `-a` on a `long long` needs no zero in a register
- [o2-mul64-moves](o2-mul64-moves.md): a 64-bit multiplication does not copy its operands

### Idioms

- [o2-div-const](o2-div-const.md): division by a constant without a divide
- [o2-sat-clamp](o2-sat-clamp.md): a clamp to a power of two becomes `usat` or `ssat`
- [o2-nested-select](o2-nested-select.md): `a > b ? (a > c ? a : c) : (b > c ? b : c)` has no branches
- [o2-fill-loop](o2-fill-loop.md): a fill loop does not load its constant in every turn

### Branches, loops and frames

- [o2-abort-tail-last](o2-abort-tail-last.md): merged `abort()` calls go to the end of the function
- [o2-unused-frame](o2-unused-frame.md): a function does not allocate a frame it never uses
- [o2-rotate-multi-carried](o2-rotate-multi-carried.md): a loop with two values summed from one array is tested at the bottom
- [o2-rotate-with-call](o2-rotate-with-call.md): a loop with a call is tested at the bottom
- [o2-range-test](o2-range-test.md): `c >= A && c <= B` is one compare
- [o2-thread-inlined-bool](o2-thread-inlined-bool.md): the 0/1 of an inlined predicate is not built and tested again
- [o2-slice-half-load](o2-slice-half-load.md): half of a 64-bit value in memory is loaded as 32 bits

### Kernel and stack performance

The open parts of the reports in [perf/](../plans/perf/README.md) that the o2 tasks do not cover. Their numbers are from October 2026,
before the optimizer became one SSA pipeline, so `kernel-battery-rerun` comes first for most of them.

- [kernel-battery-rerun](kernel-battery-rerun.md): the kernel reports say what today's compiler does
- [kernel-gvn-param-pointee](kernel-gvn-param-pointee.md): a store through a parameter does not stop GVN from numbering the parameter
- [kernel-overaligned-nrvo](kernel-overaligned-nrvo.md): a returned local aligned to 16 is built in the caller's buffer
- [kernel-shrink-wrap](kernel-shrink-wrap.md): an early exit does not save registers it does not use
- [kernel-nop-on-path](kernel-nop-on-path.md): alignment padding is not executed on a path that falls into it
- [kernel-cbz-refused](kernel-cbz-refused.md): `cbz` is used where the target is two instructions ahead
- [kernel-bool-tails](kernel-bool-tails.md): a bool from an inlined predicate goes straight to its use
- [kernel-dead-store-back-edge](kernel-dead-store-back-edge.md): a store that the next turn overwrites is removed
- [kernel-sret-cancelling-moves](kernel-sret-cancelling-moves.md): the arguments of a call are not swapped and swapped back
- [kernel-copy-relay-blocks](kernel-copy-relay-blocks.md): a struct copied through a temporary in another block is copied once
- [kernel-sret-round-trip](kernel-sret-round-trip.md): a result that is copied out of the return buffer and back stays in it
- [kernel-inline-real-ops](kernel-inline-real-ops.md): the inliner counts only operations that stay
- [kernel-inline-bottom-up](kernel-inline-bottom-up.md): a function is classified after its callees are expanded in it, and by what the call site gives
- [kernel-inline-guard-prefix](kernel-inline-guard-prefix.md): the cheap tests at the start of a function are inlined, its loop is not
- [kernel-ra-dense-first](kernel-ra-dense-first.md): a value used in every turn can take a low register from one that is hardly used
- [kernel-ra-split-cold](kernel-ra-split-cold.md): a value spilled for a cold call is in a register in the loop
- [kernel-ra-dead-high-half](kernel-ra-dead-high-half.md): a 64-bit value with a dead high half takes one register
- [kernel-search-loop-unroll](kernel-search-loop-unroll.md): a search of at most 16 elements of a constant table is unrolled
- [kernel-loop-invariants](kernel-loop-invariants.md): a loop does not reload or test again what cannot change
- [kernel-wyhash-pairs](kernel-wyhash-pairs.md): the mixing loop of Wyhash does not pack its pairs again

### Checks of the optimizer

The open points of [formal_checks.md](../plans/formal_checks.md) and the alarms of [queue_gcc_dg.md](../plans/queue_gcc_dg.md).

- [ir-check-fold-phi](ir-check-fold-phi.md): `ssa:fold` leaves no phi that reads an undefined value
- [ir-check-phi-simplify](ir-check-phi-simplify.md): `ssa:phi_simplify` leaves no use of an undefined value
- [ir-check-section-anchors](ir-check-section-anchors.md): the reason for the changed result in `darwin-sections.c` is known
- [ir-check-dg-rerun](ir-check-dg-rerun.md): the queue of gcc.dg alarms is from today's compiler
- [ir-verify-uses-and-tables](ir-verify-uses-and-tables.md): the verifier checks use counts and side tables
- [ir-exec-aggregates](ir-exec-aggregates.md): the IR interpreter runs stores of whole structs
- [ir-exec-complex-vla](ir-exec-complex-vla.md): the IR interpreter runs complex numbers and VLAs
- [ir-exec-inline-asm](ir-exec-inline-asm.md): inline asm is an event in the IR interpreter
- [ir-exec-machine-code](ir-exec-machine-code.md): the machine code of a function is compared with its IR
- [ir-vrp-instance-facts](ir-vrp-instance-facts.md): a range fact names the block it was made in
- [ir-rules-harness](ir-rules-harness.md): the local rules are C functions that a test runs on all small values
- [ir-rules-proofs](ir-rules-proofs.md): the rules for bits, folding, strength and narrowing are proved at full width
- [ir-smt-refinement](ir-smt-refinement.md): loop-free functions are compared by a solver before and after a pass
- [lifetime-oracle-borrows](lifetime-oracle-borrows.md): the lifetime oracle covers `takes` and results that borrow
- [lifetime-oracle-blocks-loops](lifetime-oracle-blocks-loops.md): the lifetime oracle covers views of ended blocks and indexed loops

### Compiler sources

Allocations and very long functions: [memory_abstraction_port.md](../plans/memory_abstraction_port.md) and
[large_function_splitting.md](../plans/large_function_splitting.md). The output of the compiler does not change in any of them.

- [mem-small-seq-vector](mem-small-seq-vector.md): a growable array that starts on the stack
- [mem-growable-arrays](mem-growable-arrays.md): the optimizer has no `realloc` loops written by hand
- [mem-pass-state](mem-pass-state.md): the state of each pass has one owner that frees it
- [split-codegen-state](split-codegen-state.md): the state of `tcc_ir_codegen_generate` is in two structs
- [split-codegen-phases](split-codegen-phases.md): code generation is five functions
- [split-codegen-ops](split-codegen-ops.md): the big cases of the code generator's switch are functions
- [split-sra](split-sra.md): `sra_objects` is four functions
- [split-lifetime-instr](split-lifetime-instr.md): `lt_instr` is four functions
- [split-load-cse](split-load-cse.md): the block loop of `load_cse` is a function per kind of instruction

### Diagnostics and sanitizers

The list "Open items" of [static_analysis_todo.md](../static_analysis_todo.md).

- [diag-stray-brace](diag-stray-brace.md): an error says the same at every -O level
- [diag-void-inline-dropped](diag-void-inline-dropped.md): a dropped call of a void `static inline` does not hide its warnings
- [diag-wconversion-gcc](diag-wconversion-gcc.md): `-Wconversion` and `-Wtautological-compare` agree with gcc
- [diag-missing-prototypes-default](diag-missing-prototypes-default.md): `-Wmissing-prototypes` can be on by default
- [diag-tainted-format](diag-tainted-format.md): `-Wtainted-format` follows three more ways data travels
- [diag-mmap-ownership](diag-mmap-ownership.md): an owned pointer can have another "none" than null
- [sanitizer-bounds-members](sanitizer-bounds-members.md): `-b` sees more accesses past an object
- [yasos-stack-margins](yasos-stack-margins.md): the stack margins of YasOS come from the tool

### yasc: lifetimes and what the optimizer may assume

The plan "strict lifetimes" in [static_analysis_todo.md](../static_analysis_todo.md), steps S1 to S4 and O1 to O7.

- [yasc-safe-ratchet](yasc-safe-ratchet.md): the ratchet counts the strict errors, and the examples have none
- [yasc-libc-annotations](yasc-libc-annotations.md): libc's yasc headers say `restrict` and `deprecated`
- [yasc-facts-subflags](yasc-facts-subflags.md): each group of yasc facts can be turned off alone
- [yasc-facts-exclusive-rest](yasc-facts-exclusive-rest.md): exclusive pointers help store forwarding and `memmove`
- [yasc-facts-valid-pointee](yasc-facts-valid-pointee.md): a parameter that cannot be null can be read early
- [yasc-facts-owned-member](yasc-facts-owned-member.md): a write through an owned member does not change its struct
- [yasc-facts-dead-before-drop](yasc-facts-dead-before-drop.md): stores to memory that is about to be freed are removed
- [yasc-facts-nonnull](yasc-facts-nonnull.md): a test of a pointer that cannot be null is folded, if asked for

### x86_64

What is left of [x86_64_target.md](../plans/x86_64_target.md).

- [x86-yasc-slices](x86-yasc-slices.md): a yasc slice holds a whole pointer on x86_64
- [x86-bitint-runtime](x86-bitint-runtime.md): `_BitInt` wider than 64 bits links on x86_64
- [x86-c23-va-start](x86-c23-va-start.md): `va_start(ap)` with one argument on x86_64
- [x86-yasc-pytests](x86-yasc-pytests.md): the yasc and diagnostic tests run with any target's compiler
- [x86-objects-past-2gb](x86-objects-past-2gb.md): code can address a global beyond 2 GB
- [x86-run-option](x86-run-option.md): `-run` runs the program, or is refused
- [x86-omit-frame-pointer](x86-omit-frame-pointer.md): `rbp` holds a value in functions that need no frame pointer
- [x86-register-moves](x86-register-moves.md): fewer register copies in x86_64 code

### Unit tests of the backend

[backend_unit_test_coverage.md](../plans/backend_unit_test_coverage.md). Coverage was measured again on 2027-01-01, as `arm-thumb-gen.c`
has since been split into eight files. Its rules hold for each: change only files under `tests/unit/`, and report a suspected bug instead
of fixing it.

- [ut-plan-refresh](ut-plan-refresh.md): the plan of the unit tests names the files that exist
- [ut-small-encoders](ut-small-encoders.md): the small encoder files are covered
- [ut-arm-link](ut-arm-link.md): the relocations and the PLT are covered
- [ut-ssa-opt-arm](ut-ssa-opt-arm.md): the ARM fusions of the SSA optimizer are covered
- [ut-gen-mem](ut-gen-mem.md): loads and stores of the Thumb backend are covered
- [ut-gen-call](ut-gen-call.md): calls of the Thumb backend are covered
- [ut-gen-frame](ut-gen-frame.md): prologue, epilogue and nested functions are covered
- [ut-gen-alu](ut-gen-alu.md): arithmetic of the Thumb backend is covered
- [ut-gen-emit](ut-gen-emit.md): constants, the literal pool and operands are covered
- [ut-gen-rest](ut-gen-rest.md): selects, complex numbers and spills are covered
- [ut-gen-fp](ut-gen-fp.md): floating point of the Thumb backend is covered
- [ut-outline](ut-outline.md): the `-Os` outliner is covered
- [ut-asm-mem](ut-asm-mem.md): memory instructions of the assembler are covered
- [ut-asm-rest](ut-asm-rest.md): the rest of the Thumb assembler is covered
- [ut-genfunc-binary](ut-genfunc-binary.md): a test binary links the function generator
- [ut-genfunc-tests](ut-genfunc-tests.md): the function generator is covered

### ARMv8-M Baseline and ARMv6-M

[thumb1_baseline_target.md](../plans/thumb1_baseline_target.md). Today almost no function compiles for Cortex-M23.

- [t1-gate](t1-gate.md): a gate counts what compiles and runs for Cortex-M23
- [t1-div](t1-div.md): division works without T32
- [t1-two-operand](t1-two-operand.md): arithmetic uses the two-operand forms
- [t1-low-registers](t1-low-registers.md): the allocator gives out r0-r7 only
- [t1-memory](t1-memory.md): loads, stores and the frame use 16-bit forms
- [t1-calls-branches](t1-calls-branches.md): calls, prologues, branches and switches use 16-bit forms
- [t1-optimized](t1-optimized.md): the optimized levels work without T32

### `__int128`

Step 6 of the [arm64 plan](../plans/arm64/README.md). The x86_64 part needs nothing of arm64 and is useful by itself.

- [int128-type](int128-type.md): `__int128` is a type on x86_64
- [int128-arithmetic](int128-arithmetic.md): arithmetic on `__int128`
- [int128-abi-x86](int128-abi-x86.md): `__int128` is passed as gcc passes it on x86_64
- [int128-speed-x86](int128-speed-x86.md): a 64x64 multiplication is one `mul`
- [int128-aarch64](int128-aarch64.md): `__int128` on aarch64

### arm64: generic code and the first compiler

Steps 0 to 2 of the [arm64 plan](../plans/arm64/README.md). Decided 2026-12-22, nothing is started. Each step's file has the design.

- [a64-props-gate](a64-props-gate.md): identity of the x86_64 code can be checked, and the target properties exist
- [a64-props-ir](a64-props-ir.md): `source/ir` asks for properties, not for a target
- [a64-props-opt](a64-props-opt.md): `source/opt` asks for properties, not for a target
- [a64-props-rest](a64-props-rest.md): frontend, objects and driver ask for properties, not for a target
- [a64-spike](a64-spike.md): `aarch64-yasc` builds and parses, with a backend that only names what is missing
- [a64-gate](a64-gate.md): `make test-aarch64` runs programs under QEMU and on the Pi
- [a64-abi-tests](a64-abi-tests.md): the ABI test makes programs for aarch64

### arm64: code generation

Steps 3 and 4. Each task takes operations out of the "not done" list; the baseline of the gate grows with it.

- [a64-gen-integers](a64-gen-integers.md): integer code without calls
- [a64-gen-memory-calls](a64-gen-memory-calls.md): globals, memory and simple calls
- [a64-gen-fp](a64-gen-fp.md): floating point
- [a64-gen-rest](a64-gen-rest.md): switches, computed goto, VLA, tail calls, atomics and builtins
- [a64-gen-optimized](a64-gen-optimized.md): the optimized levels
- [a64-abi-composites](a64-abi-composites.md): structs as arguments and results
- [a64-abi-varargs](a64-abi-varargs.md): variable arguments
- [a64-abi-gnu](a64-abi-gnu.md): nested functions, non-local goto and `__builtin_apply`

### arm64: objects, `long double`, assembler, speed

Steps 5 and 7 to 9.

- [a64-link](a64-link.md): our linker makes Linux executables
- [a64-runtime](a64-runtime.md): `aarch64-libtcc1.a`, `-run`, TLS and shared libraries
- [a64-debug-info](a64-debug-info.md): gdb works with our programs
- [a64-quad-softfloat](a64-quad-softfloat.md): a soft-float library for the 128-bit `long double`
- [a64-quad-compiler](a64-quad-compiler.md): `long double` on Linux aarch64
- [a64-inline-asm](a64-inline-asm.md): inline asm and `.S` files
- [a64-quality](a64-quality.md): `-O2` is within 1.2 times gcc's
- [a64-vector-split](a64-vector-split.md): the vectorizer's analysis does not know the target
- [a64-neon](a64-neon.md): loops use NEON

### arm64: macOS and building itself

Steps 10 and 11. macOS has no machine in CI; its gate runs by hand over ssh.

- [macos-objects](macos-objects.md): `aarch64-yasc` writes Mach-O objects that clang links
- [macos-headers](macos-headers.md): the headers of the macOS SDK compile
- [macos-linker](macos-linker.md): our linker makes signed macOS executables
- [a64-selfhost-linux](a64-selfhost-linux.md): the compiler builds itself on the Pi
- [a64-selfhost-macos](a64-selfhost-macos.md): the compiler builds itself on the Mac, and yasc runs on both

## Not tasks yet

Each of these needs a decision or a measurement first. When it is there, the steps become tasks above.

| What | What is missing |
|---|---|
| [Range loops, large `!T`, `?T`, `match`, owned slices, lambdas](../plans/yasc_ergonomics_slices_errors_lambdas.md) | approval of the draft; how a large `!T` is returned |
| [Generics, `constexpr if` in functions, mixins](../plans/yasc_generics_comptime_mixins.md) | approval of the draft; four open questions in its section 6 |
| [Inheritance, interfaces, devirtualization](../plans/yasc_oop_inheritance_and_devirtualization.md) | approval; the first phase can start after it, generics build on this |
| [The compiler written in yasc, with a stage 0 that emits C](../plans/yasc_bootstrap_and_stage0_transpiler.md) | approval; it changes how the compiler is bootstrapped |
| [Compressed error messages](../plans/error_message_lzss_compression.md) | whether 36 KB of `.rodata` are worth a generator in the build; speed comes before size so far |
| [Gates of the inliner](../plans/o2_size_and_speed_levers.md#5-inlining) | a program that shows a loss |
| [Thread-safety annotations](../static_analysis_todo.md#later) | threads in YasOS |
| `unsafe` functions ([S2](../static_analysis_todo.md#s2-unsafe)) | a need for them in the debugger |
| [The free-list scan of `malloc`](../plans/perf/malloc-free-list-scan-heap-base-shift.md) | nothing here; it is work in YasOS's libc |

## The format

`docs/tasks/<slug>.md`, from [TEMPLATE.md](TEMPLATE.md). The first lines are read by programs:

```
# <slug>: <what it does, in a few words>

**Status:** open · **Fix complexity:** L · **Depends on:** <slug>, <slug> · **Board:** no
**Plan:** [<step>](../plans/<plan>.md)
**Hidden tests:** 5 files, sha256 0123456789abcdef
```

- **Status:** `open`, or `partially done` with a section `## Done so far`. A finished task has no file: the last commit deletes it and its
  line above, and what was learned goes to the plan. **Depends on:** tasks that must be finished (deleted) first, or `none`.
- **Fix complexity:** `S` one place, `M` several functions of one area, `L` a new module or pass.
- **Board:** `required` when only cycles on the RP2350 can decide it. No hidden test and no QEMU count stands in for that.

Sections, in this order (`*` may be left out): **Goal**, **Interface*** (exact names and signatures: hidden tests call them), **Steps**,
**Done when** (each line can be measured), **Visible tests**, **Hidden tests** (what they look at), **Not in this task**, **Notes***.

## Visible and hidden tests

- **Visible** tests are in the tree and pass before the task starts. They hold what must not change: `loop_shapes_*.c` in `test_qemu.py`
  (made by `gen_loop_shapes.py`; also run with the blocks in another order), and `test_ssa_ratchet.py` (SSA forms per function, flat passes
  between them, length of loops, a program for every loop pass). The task adds its own; a ratchet that got better is lowered in the same commit.
- **Hidden** tests are outside the tree, in the bench directory (`tasks/<slug with _>/hidden`), and the implementer does not see them: other
  seeds of the same generator, and checks of the *Done when* lines. At least one fails before the task. The header has their count and
  checksum, so that a change of them shows. An implementer who finds out that one is wrong says so; it is not worked around.
- A hidden test may only ask for what *Goal*, *Interface* or *Done when* says. If it needs more, the task file is changed first.

## Target tests

A task about the generated code starts with two tests, written before it:

- **A guard** for the results, `tests/ir_tests/o2_*.c` in `test_qemu.py`. It passes today. Numbered mistakes in its source (`M(k)`, built with
  `-DMUTANT=k`) are what the change could get wrong, and `test_o2_mutants.py` fails if one of them does not show in the output.
- **A target** in `tests/ir_tests/test_o2_targets.py`: a check of the disassembly that fails today, as a strict xfail. The same check must
  hold for gcc's code, so it asks for nothing impossible. When the task is done the test reports `XPASS(strict)`: add the slug to `DONE`
  and delete the task file. A test keeps the open targets and the files here in step.

## Doing one by hand

```
git worktree add ../tcc-<slug> -b feat/<slug>       # then build: make cross
scripts/bugdesk_tasks.py grade <slug> --tree ../tcc-<slug>
```

What a change of the optimizer must pass:

1. **Correct:** `make test-ir` at all levels with `TCC_TEST_FULL=1`, unit, golden, asm, frontend, `make test-selfhost`, the x86_64 gate,
   `diff_olevels.py` over 3,000 seeds.
2. **Fast code:** instructions executed (QEMU) over every program whose object differs; cycles on the RP2350 when the task says `Board: required`.
3. **Size:** allocated bytes at `-O1`/`-O2`/`-Os` (`pass_ablation.py --against`); every file that grows by more than 100 B is explained.
4. **Compile time and memory:** instructions over the whole corpus, measured alone; peak memory of the native compiler on the largest functions.
