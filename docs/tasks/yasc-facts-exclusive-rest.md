# yasc-facts-exclusive-rest: exclusive pointers help store forwarding and `memmove`

**Status:** open · **Fix complexity:** M · **Depends on:** yasc-facts-subflags · **Board:** no
**Plan:** [the plan](../static_analysis_todo.md)
**Hidden tests:** 0 files

## Goal

`load_cse` and LICM know that a `restrict` or `owned` parameter is reached by nobody else. Store-to-load forwarding through pointers does
not, and `memmove` between two such objects is not a `memcpy`.

## Steps

1. Find which pass forwards pointer stores now (`load_cse` or `copy_fwd`) and use
   `tcc_ir_yf_alias_*` there.
2. `memmove` becomes `memcpy` when one side is exclusive and the other does not derive from it.

## Done when

- A case for each in `test_yasc_facts.py` that fires, and one with a derived pointer that does not.
- A version that takes all pointers for apart fails the test.
- `make test` passes; code compiled with `-ccompat` is identical.

## Visible tests

- The cases, written first.

## Hidden tests

- None.

## Not in this task

- Anything the steps do not name.
