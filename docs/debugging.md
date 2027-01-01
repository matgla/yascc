# Debugging the compiler

## Dumping the IR

```bash
# Show IR output
./armv8m-yasc -dump-ir -c test.c

# Dump IR after each named optimizer pass (comma-separated, or 'all')
./armv8m-yasc -dump-ir-passes=all -O2 -c test.c

# Verbose: version banner plus every file read and written
./armv8m-yasc -vv -c test.c
```

Both dump options need a compiler built with `CONFIG_TCC_DEBUG`, which is the
default (see [building.md](building.md)).

## Finding the pass that breaks a program

The getenv knobs described in `source/support/tccdbgenv.h` — `TCC_DISABLE_PASS`
and friends — bisect a miscompile to a single pass without rebuilding;
`scripts/bisect_pass.sh` and `scripts/opt_profile.py` drive them.

## Compile-time logging

Each logging scope in `source/support/log.h` is a compile-time switch. Put the
ones you want in `config-extra.mak` (read by the Makefile, ignored by git) and
rebuild from clean, because objects do not depend on that file:

```bash
echo 'CFLAGS += -DTCC_LOG_LS=1' > config-extra.mak
make clean && make cross -j$(nproc)
```

Delete `config-extra.mak` and rebuild the same way to turn logging off.

Do **not** use `make CFLAGS+=-DFOO`. A variable set on the command line
replaces the Makefile's own `CFLAGS`, so the build silently loses `-O2`,
`-Werror`, `-DCONFIG_TCC_DEBUG` and, in a sanitized build,
`-fsanitize=address`.

| Scope | Logs |
|-------|------|
| `TCC_LOG_ALL` | enable ALL logging scopes |
| `TCC_LOG_IR_GEN` | IR generation & optimization passes |
| `TCC_LOG_LOOP_OPT` | loop optimization (induction vars) |
| `TCC_LOG_IV_SR` | induction variable / strength reduction |
| `TCC_LOG_LICM` | loop-invariant code motion |
| `TCC_LOG_LS` | linear scan register allocator |
| `TCC_LOG_STACK_ALLOC` | stack frame allocation |
| `TCC_LOG_CODEGEN` | frontend code generation (source/frontend/gen/) |
| `TCC_LOG_INLINE_STRUCT` | inline struct return expansion |
| `TCC_LOG_CALLSITE` | call site processing |
| `TCC_LOG_YAFF` | YAFF object format |
| `TCC_LOG_THOP` | thumb opcode encoding trace |
| `TCC_LOG_THUMB` | thumb code generation (general) |
| `TCC_LOG_MACH` | machine-level store/assign |
| `TCC_LOG_BRANCH_OPT` | branch size optimization |
| `TCC_LOG_SCRATCH` | scratch register management |
| `TCC_LOG_RELOC` | ELF relocation processing |
| `TCC_LOG_POOL` | IR memory pool |

In code, use the `LOG_<SCOPE>(fmt, ...)` macros. Output goes to stderr with a
`[SCOPE]` prefix.

## More

- [debugging_fuzz_divergences.md](debugging_fuzz_divergences.md): from a wrong
  result at one `-O` level to a fix with a regression test.
- [ir_checks.md](ir_checks.md): the IR verifier and interpreter.
- [qemu_cycle_profiling.md](qemu_cycle_profiling.md): where the cycles go.
