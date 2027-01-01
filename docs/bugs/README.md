# Open bug reports

One file per known, unfixed tinycc bug: `docs/bugs/<short-slug>.md`. A bug
found but not fixed in the session that found it goes here; a session that
comes across a report here fixes it.

## Open reports — local review pipeline (2026-12-06)

Found by local models (scripts/bugdesk_review.py, setup next35); each confirmed by hand before it was filed.
`scripts/bugdesk_verify.py` adds its lines here.

## Open reports — found by the formal checks (2026-12-02)

Wrong code in correct C unless it says otherwise; see [../ir_checks.md](../ir_checks.md) and
[../plans/formal_checks.md](../plans/formal_checks.md).
Alarms not explained yet: [../plans/queue_gcc_dg.md](../plans/queue_gcc_dg.md).

## Open reports — object files (2026-12-28)

- [object-with-more-than-65279-sections-is-corrupt.md](object-with-more-than-65279-sections-is-corrupt.md): the
  section count overflows `e_shnum` silently; linking the object crashes.

## Open reports — x86_64 (2027-01-01)

Found by sorting the failures the x86_64 gate used to accept. Each is a line in `tests/ir_tests/x86_64_known_failures.txt`. ARM is not
affected.

- [x86-icf-ignores-the-addend.md](x86-icf-ignores-the-addend.md): plain C from `-O1` on: functions that access different
  members of one object are merged.
- [x86-bswap-of-a-comparison.md](x86-bswap-of-a-comparison.md): `__builtin_bswap32(a < b)` swaps `a`.
- [x86-inlined-float-pun-reads-xmm.md](x86-inlined-float-pun-reads-xmm.md): an inlined `memcpy` from an
  integer parameter to a `float` reads a register nobody set.
- [x86-vector-literal-misaligned.md](x86-vector-literal-misaligned.md): `&(V4){...}` is aligned to 8.
- [x86-org-counts-from-crt1.md](x86-org-counts-from-crt1.md): `.org` in a one-step compile and link.
- [x86-ulabs-is-long-long.md](x86-ulabs-is-long-long.md): wrong type of `__builtin_ulabs(x)`.
- [x86-complex-long-becomes-long-long.md](x86-complex-long-becomes-long-long.md): wrong type of
  `_Complex long` arithmetic.

Found by running the yasc and diagnostic tests on x86_64:

- [x86-register-returned-borrow.md](x86-register-returned-borrow.md): a borrowing struct returned in registers is not
  followed by `-Wlifetime`.
- [x86-stack-usage-aborts.md](x86-stack-usage-aborts.md): `-fstack-usage` and the frame size warnings abort.
- [x86-stack-protector-ignored.md](x86-stack-protector-ignored.md): `-fstack-protector*` does nothing, silently.
- [x86-ir-interpreter-not-run.md](x86-ir-interpreter-not-run.md): `TCC_IR_EXEC` checks no function.
- [x86-bcheck-not-built.md](x86-bcheck-not-built.md): a program compiled with `-b` does not link.
- [x86-slice-checks-not-eliminated.md](x86-slice-checks-not-eliminated.md): slice checks a loop proves stay.
- [x86-syntax-only-reads-arm-interfaces.md](x86-syntax-only-reads-arm-interfaces.md): `-fsyntax-only` stops at
  ARM's `include/*.ymi`.
- [x86-vectorizer-takes-no-loop.md](x86-vectorizer-takes-no-loop.md): no loop is vectorized at `-O2`.
- [x86-write-only-static-stays.md](x86-write-only-static-stays.md): a write-only static that receives a struct result stays.
- [x86-string-check-not-folded.md](x86-string-check-not-folded.md): the `-ffortify` check of a known string stays.
- [lifetime-struct-over-32-bytes.md](lifetime-struct-over-32-bytes.md): all targets: `owned` members of a local struct
  over 32 bytes are not followed.

## Not here: performance

Slow but correct code is not a bug report: it goes to [../plans/perf/](../plans/perf/README.md).

## Format

```
# <one-line statement of the defect>

**Status:** open · **Severity:** correctness (miscompile) | performance | ... · **Found:** YYYY-MM-DD (how) · **Reported by:** <human | LLM name and version, e.g. claude-opus-5-5, qwen3-coder-30b>

## Summary
## Reproducer        (C source + -O level + the wrong output or code)
## Root cause        (file:function, what check is missing)
## Regression lock   (unit test pinning the current behaviour, if any)
## Likely fix
```

`**Reported by:**` names who found the bug. For an LLM-written report, use the
model name and version as exact as you know it (`claude-sonnet-5-5`,
`qwen3-coder-30b`), so a pattern of bad or good reports can be traced to a
model; use `human` for hand-written ones. Fuzzer-filed reports use `fuzzer`.

`**Tags:** gap` marks a report found by auditing the `IR_LEGACY_GAP` markers
(`grep -rn IR_LEGACY_GAP source`): a check an optimizer helper never made.  It
may have no reproducer yet; the severity line says whether it is confirmed.
Fixing one usually means deleting its gap marker.

Reports auto-filed by the fuzzer are named `fuzz_<profile>_seed<N>.md`, with
the seed's generated source frozen at `repro/fuzz_<profile>_seed<N>.c`.
`tests/fuzz/triage_olevels.sh` files one per triaged divergent seed via
`tests/fuzz/bug_report.py` — a no-op when a report with that filename already
exists, so re-sweeps never duplicate (delete the report in the fixing commit
first, per the rule below). They arrive from the template above with the
triage table filled in and Root cause/Likely fix still open; treat them like
any hand-written report.

When fixed: flip any `_bug` unit-test lock the report names, add an IR test,
and delete the report in the fixing commit (git history keeps it).
