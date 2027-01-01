# yasc-facts-owned-member: a write through an owned member does not change its struct

**Status:** open · **Fix complexity:** L · **Depends on:** yasc-facts-subflags · **Board:** no
**Plan:** [the plan](../static_analysis_todo.md)
**Hidden tests:** 0 files

## Goal

O5. After `b->data[i] = x`, `b->len` is loaded again, although no object owns the memory it lies in.

## Steps

1. First the checker: storing into an object an owned pointer to memory that contains the object is an error. Without this rule the fact
   is wrong.
2. Then `tcc_ir_yf_alias_*`: a base loaded from an `owned` member is apart from the struct it was loaded from.

## Done when

- The loop `for (i = 0; i < b->len; i++) b->data[i] = 0;` loads `len` once.
- The checker refuses the case that would break it.
- `make test` passes; code compiled with `-ccompat` is identical.

## Visible tests

- Both cases, written first.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
