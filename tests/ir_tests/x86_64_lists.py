"""The two lists of tests the x86_64 target treats apart (conftest.py, scripts/x86_64_gate.py):

    x86_64_exclusions.txt      tests about ARM code: not collected on x86_64
    x86_64_known_failures.txt  tests that run and fail, each with its open report

One `PATTERN  # REASON` per line.  PATTERN is an fnmatch over `FILE::TEST_NAME`
in which `[` and `]` are literal (pytest ids are full of them).
"""
import fnmatch
import functools
import re
from pathlib import Path

HERE = Path(__file__).resolve().parent
TOP = HERE.parents[1]
EXCLUSIONS = HERE / "x86_64_exclusions.txt"
KNOWN_FAILURES = HERE / "x86_64_known_failures.txt"
_REPORT_RE = re.compile(r"docs/(?:tasks|bugs)/[\w.-]+\.md")


def load_rules(path):
    """((pattern, reason), ...); a line without a reason is an error."""
    out = []
    for n, line in enumerate(Path(path).read_text().splitlines(), 1):
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        pattern, sep, reason = line.partition("#")
        if not sep or not reason.strip():
            raise SystemExit(f"{path}:{n}: no reason given: {line}")
        out.append((pattern.strip(), reason.strip()))
    return tuple(out)


def load_known_failures(path=KNOWN_FAILURES, top=TOP):
    """load_rules(), where every reason names a report that exists: who fixes
    the defect deletes the report, and this then asks for the line to go too."""
    rules = load_rules(path)
    for pattern, reason in rules:
        m = _REPORT_RE.search(reason)
        if not m or not (Path(top) / m.group(0)).exists():
            raise SystemExit(f"{path}: {pattern}: names no open report in docs/tasks or docs/bugs: {reason}")
    return rules


@functools.lru_cache(maxsize=None)
def _compiled(rules):
    """Each rule's regex, and one of all: most of the 30 000 tests match none."""
    one = [fnmatch.translate(p.replace("[", "\0").replace("]", "[]]").replace("\0", "[[]")) for p, _ in rules]
    return re.compile("|".join(one) or r"(?!)"), [re.compile(r) for r in one]


def find_rule(rules, test_id):
    """The first rule that covers `FILE::TEST_NAME`, or None."""
    any_of, each = _compiled(rules)
    if not any_of.match(test_id):
        return None
    return next(rule for rule, rx in zip(rules, each) if rx.match(test_id))
