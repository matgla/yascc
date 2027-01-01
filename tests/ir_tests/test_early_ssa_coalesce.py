"""Early SSA gives every phi a variable of its own and copies on each edge into
it; deconstruction has to merge them back.  It gave up on a function with more
than 512 locals or 8192 instructions, whatever the number of copies: Zig's
main.buildOutputType grew from 30 KB to 890 KB, with a 155 KB frame."""
import os
import subprocess
from pathlib import Path

import pytest

from tcc_target import BINUTILS, TARGET_COMPILER

ROOT = Path(__file__).resolve().parents[2]


def _source(options, shared, padding):
    """An option parser: every arm of the loop sets one local, the arms meet in
    a few SHARED places, and all the locals are read after the loop, so each
    place gets a phi of each.  PADDING more locals have no part in that; with
    them the function is past what the register allocator coalesces itself."""
    lines = ["int next(void); void use(int, int); int get(int);", "void parse(void) {"]
    lines += [f"  int v{i} = get({i});" for i in range(options)]
    lines += ["  for (;;) {", "    int c = next();", "    if (c < 0) break;"]
    lines += [f"    if (c == {3 * i + 1}) {{ v{i} = next(); goto shared{i % shared}; }}" for i in range(options)]
    lines += ["    continue;"]
    lines += [f"    shared{k}: if (get({k})) use({k}, c); continue;" for k in range(shared)]
    lines += ["  }"]
    lines += [f"  use({i}, v{i});" for i in range(options)]
    lines += [f"  {{ int p{i} = get({i}); if (p{i}) p{i} = next(); use(p{i}, p{i}); }}" for i in range(padding)]
    return "\n".join(lines + ["}"]) + "\n"


def _text_size(tmp_path, source, disabled=None):
    env = dict(os.environ)
    env.pop("TCC_DISABLE_PASS", None)
    if disabled:
        env["TCC_DISABLE_PASS"] = disabled
    src, obj = tmp_path / "parse.c", tmp_path / "parse.o"
    src.write_text(source)
    subprocess.run([str(TARGET_COMPILER), "-ccompat", "-O2", "-c", str(src), "-o", str(obj)], env=env, check=True)
    out = subprocess.run([BINUTILS + "size", str(obj)], capture_output=True, text=True, check=True).stdout
    return int(out.splitlines()[1].split()[0])


@pytest.mark.parametrize("options,shared,padding", [(80, 20, 0), (80, 20, 1500), (150, 40, 2500)])
def test_phi_copies_are_merged(tmp_path, options, shared, padding):
    source = _source(options, shared, padding)
    early = _text_size(tmp_path, source)
    without = _text_size(tmp_path, source, "ssa:early")
    assert early <= without * 1.15, (early, without)
