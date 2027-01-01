# The QEMU tests accept `--compiler` and do not use it

**Status:** open · **Severity:** test infrastructure (a broken compiler is reported as passing) · **Found:** 2027-01-01 (mutation
runs of the o2 guards against deliberately broken compilers) · **Reported by:** claude-opus-5-6

## Summary

`pytest --compiler PATH` is an option of every suite under `tests/`. `test_qemu.py` takes it without a word and builds its programs
with `armv8m-yasc` of the tree. Whoever tests another compiler this way (an old version, a build with a fault in it, a build with one
pass changed) gets the result of the tree's compiler. That is how it was found: a compiler with a fault gave "20 passed".

## Reproducer

```
cd tests/ir_tests
../../.venv/bin/python -m pytest -q --compiler /bin/false test_qemu.py -k 'o2_div_const and O0'
```

Result: `1 passed`. Expected: a failure, as `/bin/false` compiles nothing.

## Root cause

- `tests/conftest.py` (`pytest_addoption`) and `tests/ir_tests/conftest.py` register the option.
- `tests/ir_tests/qemu_run.py`, `CompileConfig`: with `compiler` None it takes `TARGET_COMPILER`.
- `tests/ir_tests/test_qemu.py`, `_run_qemu_test`: makes the `CompileConfig` without a compiler and never asks for the option.
- `tests/ir_tests/tcc_target.py`: `TARGET_COMPILER` is always `<target>-yasc` in the root of the tree.

These do not use the option either: `test_gcc_torture_ir.py` (`compiler = TARGET_COMPILER`), `test_x86_64_abi.py`,
`test_codegen_asm.py` and `test_o2_targets.py` (`armv8m-yasc` by path). The golden IR tests and `tests/frontend`, `tests/debug`,
`tests/runtime` and `tests/selfhost` do use it.

## Regression lock

None. The test to add: the command above, run as a subprocess, must fail.

## Likely fix

Set the default in one place: `pytest_configure` of `tests/ir_tests/conftest.py` passes the option to `tcc_target.py`, and every file
above takes its compiler from there. With `pytest -n` each worker has to get it too. A suite that cannot use another compiler should
stop with an error when the option is given.

Look out for the second half of it: `tests/ir_tests/qemu/mps2-an505/Makefile` recognises our compiler by its name
(`findstring armv8m-yasc,$(CC)`). Under another name it gets gcc's options and stops with
`invalid option -- '--specs=rdimon.specs'`. Until this is fixed, a compiler under test has to be called `armv8m-yasc`, and
`qemu_run.TARGET_COMPILER` has to be set to it.

**Fix complexity:** S
