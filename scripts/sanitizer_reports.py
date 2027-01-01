#!/usr/bin/env python3
"""Fail on any report the sanitizers left in a directory (ASAN_OPTIONS=log_path=DIR/report).

    scripts/sanitizer_reports.py DIR

Prints each distinct report once, with how often it came.  Exit code 1 when
there is one, 2 when DIR is missing: then nothing was being watched."""
import collections
import pathlib
import re
import sys


def key(text):
    """What stays the same between runs: no pid, address, size or build id."""
    return re.sub(r"==\d+==|0x[0-9a-f]+|\b\d+ (?:byte|object)\S*|\(BuildId.*", "", text)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    where = pathlib.Path(sys.argv[1])
    if not where.is_dir():
        print("%s: no such directory, so no report was being collected" % where)
        sys.exit(2)
    texts = [p.read_text(errors="replace") for p in sorted(where.iterdir())]
    texts = [t for t in texts if t.strip()]
    count, first = collections.Counter(), {}
    for t in texts:
        count[key(t)] += 1
        first.setdefault(key(t), t)
    for k, n in count.most_common(20):
        print("---- %d time(s):\n%s" % (n, first[k][:6000]))
    print("%d sanitizer report(s), %d distinct" % (len(texts), len(count)))
    sys.exit(bool(texts))


if __name__ == "__main__":
    main()
