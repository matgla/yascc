# Testing

```bash
# Fetch the GCC torture tests (one-time). Only gcc.c-torture (~16 MB) is
# pulled, sparsely, not the whole gcc repo (~1.3 GB):
make download-gcc-tests        # or: bash tests/gcctestsuite/download_gcc_tests.sh

# Full suite: IR tests + asm + unit tests + frontend/linker/debug/runtime/selfhost
make test -j16

# Same, but sequential — clean logs
make test-sequential

# Everything above plus the GCC torture tests
make test-all
```

## Individual suites

| Target | Scope |
|--------|-------|
| `make test-ir` | The primary QEMU corpus in `tests/ir_tests/` |
| `make ut` | Host unit tests for individual optimizer passes |
| `make test-asm` | Thumb-2 encoder tests (`tests/thumb/armv8m/`) |
| `make test-fp FLOAT_ABI=…` | Float tests under one ABI (see [float ABI](guides/float_abi_and_fp_libs.md)) |
| `make test-selfhost` | The compiler compiling its own sources |
| `make test-frontend`, `test-linker`, `test-debug`, `test-runtime` | Per-subsystem suites |
| `make test-gcc-torture-compile`, `test-gcc-torture-execute` | GCC torture, split by phase |
| `make test-x86_64` | The x86_64 compiler, run natively: every test file but those about ARM code |
| `make test-golden-ir` | Golden IR dumps (needs a `CONFIG_TCC_DEBUG` build) |

`make help` lists the rest.

## Running one file

```bash
cd tests/ir_tests

# Compile and run a single file
python run.py -c mytest.c

# With optimization
python run.py -c mytest.c --cflags="-O1"

# Dump IR
python run.py -c mytest.c --cflags="-O1" --dump-ir

# Compare against GCC, pass program arguments, or attach a debugger
python run.py -c mytest.c --gcc arm-none-eabi-gcc
python run.py -c mytest.c -a arg1 arg2
python run.py -c mytest.c --gdb
```

## Writing tests

- Programs that compile and run under QEMU: `tests/ir_tests/`, registered in
  `test_qemu.py` (see "Adding Tests" in [AGENTS.md](../AGENTS.md)).
- Host unit tests for single passes: [writing_unit_tests.md](writing_unit_tests.md).
- Fuzzing: [fuzz_triage_guide.md](fuzz_triage_guide.md).
