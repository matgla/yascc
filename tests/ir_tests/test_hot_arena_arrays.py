"""The arrays in the fast arena are resized and freed by the arena's functions.

On the device tcc_hot_mallocz takes them from one block of SRAM.  The host cross
has no arena, tcc_hot_* is the plain heap there, and a tcc_realloc of such an
array works in every host test and corrupts the heap on the board
(gvn_hoist_symaddrs: half of the self-host's files).  A host compiler built
with CFLAGS=-DTCC_ALLOC_BACKTRACE has the arena, and ASan then sees the rest.
"""

import re
from pathlib import Path

SOURCE = Path(__file__).parent.parent.parent / "source"
ARRAYS = r"\b(?:instr_to_block|compact_instructions|iroperand_pool)"


def test_hot_arrays_use_the_arena_functions():
    bad = []
    for path in sorted(SOURCE.rglob("*.c")):
        text = path.read_text(errors="replace")
        for m in re.finditer(r"\btcc_(?:free|realloc)\(\s*[\w>.-]*" + ARRAYS + r"\s*[,)]"
                             r"|" + ARRAYS + r"\s*=\s*(?:\([^()]*\)\s*)?tcc_(?:malloc|mallocz|realloc)\(", text):
            bad.append(f"{path.relative_to(SOURCE)}:{text.count(chr(10), 0, m.start()) + 1}: {m.group(0)}")
    assert not bad, "\n".join(bad)
