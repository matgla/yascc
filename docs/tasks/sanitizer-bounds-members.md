# sanitizer-bounds-members: `-b` sees more accesses past an object

**Status:** open · **Fix complexity:** L · **Depends on:** none · **Board:** no
**Plan:** [the open items](../static_analysis_todo.md)
**Hidden tests:** 0 files

## Goal

Not caught: one member running into the next, structs passed or returned by value, library functions called through a pointer or not
wrapped (`stpcpy`, `mempcpy`, `memchr`, `strnlen`, the `printf` family, `siglongjmp`), `&x + 1` of a scalar, and regions first registered
after a return that a loop reaches again.

## Steps

1. A program per case that must stop with an error, and one that must not.
2. The library wrappers first: small and independent.
3. Then structs by value and late regions.
4. Members need bounds narrowed at the member access; do that behind its own option, since containers reach back from a member on purpose.

## Done when

- Each case is caught, and `tests/ir_tests` runs under `-b` as before.
- `make test` passes; a file that compiled before still compiles, unless the goal says otherwise.

## Visible tests

- The programs, written first.

## Hidden tests

- None.

## Not in this task

- Speed of `-b`.
