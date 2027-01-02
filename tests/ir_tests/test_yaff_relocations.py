#
# Copyright (c) 2026 Mateusz Stadnik
#
# This library is free software; you can redistribute it and/or
# modify it under the terms of the GNU Lesser General Public
# License as published by the Free Software Foundation.
#
"""What the YAFF writer asks the loader to move.

A `.long a` with `.set a, 5` got a relocation as if 5 were an offset into the
code: on the device the word held an address (1016_asm_set_reassign).  The
linker's own symbols (__bss_start__) are absolute as well, but are addresses.
`movw/movt #:lower16:sym` was left at its link-time value without a word
(1009_asm_movw_lower16_operator).  And `.init_array.00200` written in C, which
is PROGBITS, stopped the link (bug_init_array_no_padding).
"""

import struct
import subprocess
from pathlib import Path

import pytest

from tcc_target import TARGET_COMPILER

CURRENT_DIR = Path(__file__).parent
TCC_TOP = CURRENT_DIR.parent.parent
TCC = TARGET_COMPILER

pytestmark = pytest.mark.skipif(not TCC.exists(), reason="needs the compiler")

# YaffHeader (source/obj/tccyaff.h), packed
DATA_LENGTH = 16
SYMBOL_TABLE_RELOCATIONS_AMOUNT = 36
LOCAL_RELOCATIONS_AMOUNT = 40
DATA_RELOCATIONS_AMOUNT = 44
RELOCATIONS_OFFSET = 80


def _link(tmp_path, source):
    src = tmp_path / "t.c"
    src.write_text(source)
    out = tmp_path / "t.yaff"
    proc = subprocess.run(
        [str(TCC), "-ccompat", "-w", f"-B{TCC_TOP}", f"-L{TCC_TOP}/lib", f"-L{TCC_TOP}/lib/fp", "-nostdlib", "-fpie",
         "-fPIE", "-Wl,-section-alignment=0x4", "-Wl,-oformat=yaff", "-o", str(out), str(src)],
        capture_output=True, text=True,
    )
    return proc, out


def _data_relocations(path):
    """(patched offset, section, value) of each data relocation"""
    data = path.read_bytes()
    word = lambda at: struct.unpack_from("<I", data, at)[0]
    start = word(RELOCATIONS_OFFSET) + 8 * (word(SYMBOL_TABLE_RELOCATIONS_AMOUNT) + word(LOCAL_RELOCATIONS_AMOUNT))
    out = []
    for k in range(word(DATA_RELOCATIONS_AMOUNT)):
        a, b = struct.unpack_from("<II", data, start + 8 * k)
        out.append((a, b))
    return out


def _count(tmp_path, source):
    proc, out = _link(tmp_path, source)
    assert proc.returncode == 0, proc.stdout + proc.stderr
    return len(_data_relocations(out))


BASE = 'int keep[2] = {1, 2}; void _start(void) { keep[0]++; }\n'


def test_absolute_symbol_is_not_moved(tmp_path):
    base = _count(tmp_path, BASE)
    number = '__asm__(".data\\n.global w\\nw: .long five\\n.set five, 5\\n.text\\n");\n'
    assert _count(tmp_path, BASE + number) == base
    label = '__asm__(".data\\n.global w\\nw: .long w\\n.text\\n");\n'
    assert _count(tmp_path, BASE + label) == base + 1


def test_linker_symbol_is_moved(tmp_path):
    base = _count(tmp_path, BASE + "int z[4]; int *p = z;\n")
    assert base >= 1
    assert _count(tmp_path, BASE + "int z[4]; extern int __bss_start__[]; int *p = __bss_start__;\n") == base


@pytest.mark.parametrize("target, ok", [("keep", False), ("five", True)])
def test_movw_of_an_address(tmp_path, target, ok):
    proc, _ = _link(tmp_path, BASE + '__asm__(".globl five\\n.set five, 5\\n");\n'
                    'int f(void) { int r; __asm__("movw %%0, #:lower16:%s\\n movt %%0, #:upper16:%s" : "=r"(r)); return r; }\n'
                    % (target, target))
    if ok:
        assert proc.returncode == 0, proc.stdout + proc.stderr
    else:
        assert proc.returncode != 0
        assert "movw/movt of the address of 'keep'" in proc.stderr


def test_prioritized_init_array_from_c(tmp_path):
    # collected behind __yaff_initfini: {2 constructors, 0 destructors, second, first}
    proc, out = _link(tmp_path, BASE + """
void first(void) { keep[0] = 3; }
void second(void) { keep[1] = 4; }
__attribute__((section(".init_array.00300"), used)) static void (*const p1)(void) = first;
__attribute__((section(".init_array.00200"), used)) static void (*const p2)(void) = second;
""")
    assert proc.returncode == 0, proc.stdout + proc.stderr
    assert struct.pack("<II", 2, 0) in out.read_bytes()
