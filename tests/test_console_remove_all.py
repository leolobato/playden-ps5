# SPDX-License-Identifier: GPL-3.0-or-later
"""Console code never calls std::filesystem::remove_all.

It crashes the PS5 title (results/20261007-game-removal): libc++ walks the tree by directory descriptor, which the
title can't do. The host runs it fine, so only the source shows the mistake. Remove a tree with a walk by absolute
path (lstat/unlink/rmdir) instead.
"""
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]
CALL = re.compile(r"\bremove_all\s*\(")


def code_lines(text):
    """Lines without // comments, block comments or string literals."""
    text = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), text, flags=re.S)
    for number, line in enumerate(text.splitlines(), 1):
        line = re.sub(r'"(?:\\.|[^"\\])*"', '""', line)
        yield number, line.split("//", 1)[0]


def main():
    found = []
    for path in sorted((ROOT / "src").rglob("*")):
        if path.suffix not in (".cpp", ".h", ".hpp", ".cc"):
            continue
        for number, line in code_lines(path.read_text(errors="replace")):
            if CALL.search(line):
                found.append(f"{path.relative_to(ROOT)}:{number}: {line.strip()}")
    if found:
        print("std::filesystem::remove_all crashes the console title; walk the tree by path instead:")
        print("\n".join(found))
        return 1
    print("console_remove_all: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
