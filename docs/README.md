# Documentation

## Using the compiler

- [checks.md](checks.md): every warning and run-time check, with examples
- [Floating point](guides/float_abi_and_fp_libs.md): ABI, FPU and runtime library flags
- [optimizations/flags.md](optimizations/flags.md): optimization flags
- [tcc_format.md](tcc_format.md): the source formatter, `yasc -format`
- [hot_text.md](hot_text.md): placing hot code in RAM

## The yasc language

Start with the [tutorial](../examples/yasc/README.md); the
[cheat sheet](yasc/cheatsheet.md) has the whole dialect on one page.

- [errors.md](yasc/errors.md): `defer`, `errdefer` and error unions
- [methods.md](yasc/methods.md), [slices.md](yasc/slices.md),
  [casts.md](yasc/casts.md), [default_args.md](yasc/default_args.md)
- [modules.md](yasc/modules.md), with an [example](../examples/yasc_modules/README.md)
- [c_headers.md](yasc/c_headers.md) and [c_api.md](yasc/c_api.md): giving C code access to yasc code
- [editor.md](yasc/editor.md): editor support

## Building and testing

- [building.md](building.md): configure options, x86_64, the container
- [native_build.md](native_build.md): building on YasOS
- [testing.md](testing.md): the test suites and how to run one file
- [writing_unit_tests.md](writing_unit_tests.md): host unit tests

## Working on the compiler

- [architecture.md](architecture.md): differences from TinyCC, source tree
- [coding_guidelines.md](coding_guidelines.md)
- [optimizations/](optimizations/architecture.md): how the optimizer is built
- [Porting a pass to SSA](guides/ssa_porting_guide.md)
- [inline_guard_heads.md](inline_guard_heads.md): partial inlining of guarded functions

Debugging and analysis:

- [debugging.md](debugging.md): IR dumps, bisecting passes, logging
- [debugging_fuzz_divergences.md](debugging_fuzz_divergences.md) and
  [fuzz_triage_guide.md](fuzz_triage_guide.md)
- [ir_checks.md](ir_checks.md): IR verifier and interpreter
- [qemu_cycle_profiling.md](qemu_cycle_profiling.md) and
  [metrics_dashboard.md](metrics_dashboard.md)
- [find_unused_functions.md](find_unused_functions.md)

Project state:

- [bugs/](bugs/README.md): open bug reports; [bugs.md](bugs.md): known bugs
- [static_analysis_todo.md](static_analysis_todo.md): checks still missing
- [tasks/](tasks/README.md), [plans/](plans/), [review/](review/README.md)
