# An object with more than 65279 sections is written corrupt, without an error

**Status:** open · **Severity:** correctness (invalid object, then a linker crash) · **Found:** 2026-12-28 (sizing a link memory test) · **Reported by:** claude-opus-5-6

## Summary
`-ffunction-sections` gives every function a `.text.<fn>` and a `.rel.text.<fn>`. From about 32600 functions with
relocations on, the section count does not fit the 16-bit `e_shnum` and is cut to its low bits; `tcc -c` reports
success. Linking the object reads outside its section names and crashes.

## Reproducer
```bash
python3 -c 'print("int g(int);" + "".join(f"int f{i}(int a) {{ return g(a); }}\n" for i in range(40000)))' > a.c
armv8m-tcc -O0 -w -ffunction-sections -c a.c -o a.o
readelf -h a.o     # Number of section headers: 14475, not 80011
armv8m-tcc -nostdlib a.o -o a.elf   # SIGSEGV
```
ASan: heap-buffer-overflow in `section_name_hash` < `find_existing_section` < `tcc_load_object_file`.
gcc writes such an object with `e_shnum` 0 and the count in `sh_size` of section 0.

## Root cause
The object writer in `source/obj/tccelf_output.c` stores the count and `e_shstrndx` in the 16-bit header fields, and
symbols' section numbers in the 16-bit `st_shndx`, with no check. `tcc_load_object_file`
(`source/obj/tccelf_load.c`) trusts `e_shstrndx` and every `sh_name`.

## Likely fix
At least an error from the writer when there are `SHN_LORESERVE` sections or more, and range checks of
`e_shstrndx` and `sh_name` in the loader. Full support is the ELF extended numbering: section 0's `sh_size` and
`sh_link`, `SHN_XINDEX` and a `SHT_SYMTAB_SHNDX` section.
