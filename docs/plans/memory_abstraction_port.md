# Memory: the allocations of the optimizer through the existing containers

Open: growable arrays and the state of passes. Done, and in this file's history (`git show e4dedc88:docs/plans/memory_abstraction_port.md`):
`unique_ptr`, buffers of fixed size (`small_sequence`), and the bit sets of the data flow (`bitspan`, `bit_matrix`).

## Why

1. **Safety.** An array that frees itself at the end of its scope survives an early `return` that somebody adds later.
2. **Less heap traffic on the device.** The heap is slow there and the stack of the process is about 32 KB. Only a container with inline storage
   avoids the allocation: `small_sequence` does, `scoped_vector` always allocates.

Not a goal: removing every `tcc_malloc`. State that one function makes and another frees stays as it is.

## The containers

| container | header in `source/memory/include/memory/` | for |
|---|---|---|
| `scoped_vector(T)` | `vector.h` | growable, always on the heap |
| `small_sequence(T)` | `small_sequence.h` | size known at the start, inline first |
| `small_seq_vector(T)` | `small_seq_vector.h`, **to be written** | growable, inline first |
| `dynamic_bitset`, `bitspan`, `bit_matrix` | `dynamic_bitset.h`, `bitspan.h`, `bit_matrix.h` | bit sets |
| `defer(fn)` | `utils/defer.h` in `source/utils/include/` | any action at the end of a scope; it cannot capture a pointer |

`tcc_malloc` stops the compiler when memory runs out, so a caller need not test the result of a `push_back`.

## Steps

1. **`small_seq_vector`** ([task](../tasks/mem-small-seq-vector.md)). Like LLVM's `SmallVector`, modelled on `small_sequence` with the same
   `_DEFINE` and `_DEFINE_WITH_ALLOCATOR`.
2. **Growable arrays** ([task](../tasks/mem-growable-arrays.md)) in `cmp_eq.c`, `gvn.c`, `load_cse.c`, `global_addr_hoist.c` and
   `const_var_prop.c`.
3. **State of passes** ([task](../tasks/mem-pass-state.md)) in `cprop.c`, `gvn.c`, `global_addr_hoist.c`, `load_cse.c` and `var_tmp_fwd.c`. Used in one
   scope: a cleanup at its end. Returned to another function: an explicit `_init` and `_free`, as a cleanup would free it too early.

## Choosing the inline size

Measure; do not guess. For the ranges of `vrp.c` the sizes over `gcc.c-torture` were not spread evenly: 73% of the calls needed 26 or 28 slots. Room
for 16 would have served 19.5% of them, 32 serves 95.8%, and 64 serves 97.9%.

- Cover the common case, not the largest. A few hundred bytes for one buffer; add up those that are in one frame.
- Bit sets: 64 bytes. Arrays of `int`: 64 elements. Structs: at most 512 bytes together, and look whether the struct can be packed first.

## Checks

The object code of all suites is identical (`scripts/corpus_identity.py`), `make ut` passes with the leak check, and so does `make test`.
