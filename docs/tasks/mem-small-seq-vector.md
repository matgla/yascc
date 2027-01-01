# mem-small-seq-vector: a growable array that starts on the stack

**Status:** open · **Fix complexity:** M · **Depends on:** none · **Board:** no
**Plan:** [the plan](../plans/memory_abstraction_port.md)
**Hidden tests:** 0 files

## Goal

`small_sequence` has a fixed size and `vector` always allocates. Passes that usually push a few items write the growing by hand.

## Steps

1. `source/memory/include/memory/small_seq_vector.h`: inline storage, `push_back` that moves to the heap, `pop_back`, cleanup at the end
   of the scope.
2. `tests/unit/arm/armv8m/test_small_seq_vector.c`: the move to the heap, cleanup, a failed allocation.
3. First user: the fact stack of `source/opt/ssa/cfg/cmp_eq.c`.

## Done when

- The unit tests pass with the leak check on, in the `build_unique_ptr` binary.
- `scripts/corpus_identity.py`: every object is identical.
- `make test` passes; compile time over the corpus is within 1%.

## Visible tests

- The unit tests, written first.
- The suites as they are; no result changes.

## Hidden tests

- None.

## Not in this task

- Other users; `mem-growable-arrays`.
