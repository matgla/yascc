"""Do the guards of the -O2 tasks notice a wrong result?

Each o2_*.c has numbered mistakes, `M(k)` in the source: what a change of its task could get wrong (a range one too long, a byte
read with the wrong sign, a loop that must not run).  Built by the host's gcc, the program itself has to print exactly its .expect
file, and with -DMUTANT=k it must not.  A mutant that survives means a hole in the guard: add the missing input to the program.
"""

import re
import subprocess
from pathlib import Path

import pytest

HERE = Path(__file__).parent
PROGRAMS = sorted(HERE.glob("o2_*.c"))
MUTANTS = [(p, k) for p in PROGRAMS for k in sorted({int(m) for m in re.findall(r"\bM\((\d+)\)", p.read_text())})]
CC = ["gcc", "-m32", "-funsigned-char", "-w"]


@pytest.fixture(scope="session")
def host_m32(tmp_path_factory):
    src = tmp_path_factory.mktemp("m32") / "t.c"
    src.write_text("#include <stdio.h>\nint main(void) { return 0; }\n")
    try:
        ok = subprocess.run([*CC, str(src), "-o", str(src.with_suffix(""))], stderr=subprocess.DEVNULL).returncode == 0
    except FileNotFoundError:
        ok = False
    if not ok:
        pytest.skip("no gcc that builds 32-bit programs")


def output(prog, flags, tmp_path):
    exe = tmp_path / "t"
    subprocess.run([*CC, *flags, str(prog), "-o", str(exe)], check=True)
    r = subprocess.run([str(exe)], stdout=subprocess.PIPE, text=True, timeout=20)
    return r.returncode, r.stdout


@pytest.mark.parametrize("flags", [["-O0"], ["-O2"], ["-O1", "-fsanitize=undefined", "-fsanitize-trap=all"]], ids=["O0", "O2", "ubsan"])
@pytest.mark.parametrize("prog", PROGRAMS, ids=lambda p: p.stem)
def test_guard_prints_its_expect_file(prog, flags, tmp_path, host_m32):
    assert output(prog, flags, tmp_path) == (0, prog.with_suffix(".expect").read_text())


@pytest.mark.parametrize("prog,k", MUTANTS, ids=[f"{p.stem}-{k}" for p, k in MUTANTS])
def test_guard_notices_mutant(prog, k, tmp_path, host_m32):
    assert output(prog, ["-O0", f"-DMUTANT={k}"], tmp_path) != (0, prog.with_suffix(".expect").read_text()), \
        f"{prog.name}: mistake {k} does not show in the output"


def test_mutants_are_numbered_without_gaps():
    for p in PROGRAMS:
        ks = [k for q, k in MUTANTS if q == p]
        assert ks and ks == list(range(1, len(ks) + 1)), p.name
