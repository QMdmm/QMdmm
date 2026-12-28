#!/usr/bin/env python3
#
# The gate for AGENTS.md's "Timing constants in tests" section: a wait for an
# event is bounded by a named constant whose comment carries both readings,
# not by a bare number written where the wait stands.
#
# The calls this gate reads, and where the bound sits in each:
#
#   QTRY_VERIFY_WITH_TIMEOUT(expr, timeout)
#   QTRY_COMPARE_WITH_TIMEOUT(actual, expected, timeout)
#   QTRY_VERIFY2_WITH_TIMEOUT(expr, message, timeout)
#   QTest::qWaitFor(predicate, timeout)
#   QAbstractSocket::waitForConnected(msecs)
#   QAbstractSocket::waitForDisconnected(msecs)
#   QAbstractSocket::waitForReadyRead(msecs)
#   QTcpServer::waitForNewConnection(msec[, timedOut])
#   QProcess::waitForStarted(msecs)
#   QProcess::waitForBytesWritten(msecs)
#   QProcess::waitForFinished(msecs)
#   TestCase.tryVerify(func, timeout[, message])                  (QML)
#   TestCase.tryCompare(actual, property, expected, timeout[, message])
#                                                                 (QML)
#
# For the C++ calls the bound is the last argument, except for
# QTcpServer::waitForNewConnection, whose msec is the first argument and which
# may take a bool *timedOut after it. The call is a hit when that argument is a
# numeric literal -- 5000, 5000u, 5'000, 0x1388, -1 -- rather than a name. For
# the QML calls the bound is the second argument of
# tryVerify and the fourth of tryCompare: tryVerify may carry a message after
# it, and tryCompare's third argument is the expected value, which can itself
# be a number and is not a bound. QTest::qWait, QTest::qSleep and QML's wait()
# are deliberately not in this family: they sleep for a fixed stretch instead
# of waiting for an event, so there is nothing for their length to cover.
#
# The pathspec is the C++ sources and headers and the QML tests under
# QMdmm*/test/*, where the test translation units, the helpers they share and
# the QML cases live. Production code calls some of these functions too
# (QMdmmCtl/src/main.cpp and QMdmmGui/src/gameclient.cpp do) and stays out of
# the pathspec on purpose: the rule is the test one.
#
# Comments and string literals are blanked out before the calls are looked
# for, so a call named in prose is not a hit. The blanking keeps every newline
# where it was, so a reported line number is the one in the file. A call that
# spans several lines is read whole, and only commas at the call's own depth
# split its arguments.
#
# A bare literal may be allowed in .github/wait-bound-allowlist.txt: one line
# per file, path, a TAB, how many lines in that file may carry one, a TAB and
# why. The list is held in both directions -- a file with more such lines than
# its entry says turns this red, and so does a file with fewer -- and an empty
# list is valid, because the tree is expected to carry none.
#
# Usage: check-wait-bounds.py
# Run it from anywhere, inside the checkout or not: the tree is found from
# this script's own place, the same way check-fixed-width.sh finds it.

import re
import subprocess
import sys
from pathlib import Path

PATHS = ("QMdmm*/test/*.cpp", "QMdmm*/test/*.h", "QMdmm*/test/*.qml")
ALLOWLIST = ".github/wait-bound-allowlist.txt"

FAMILIES = (
    "QTRY_VERIFY_WITH_TIMEOUT",
    "QTRY_COMPARE_WITH_TIMEOUT",
    "QTRY_VERIFY2_WITH_TIMEOUT",
    "qWaitFor",
    "waitForConnected",
    "waitForDisconnected",
    "waitForFinished",
    "waitForBytesWritten",
    "waitForReadyRead",
    "waitForStarted",
    "waitForNewConnection",
)

CALL_RE = re.compile(r"\b(" + "|".join(FAMILIES) + r")\b\s*\(")

# The C++ calls, and which of their arguments is the bound. The bound is the
# last argument except for QTcpServer::waitForNewConnection, where it is the
# first and a bool *timedOut may stand after it: reading that call by its last
# argument would miss 5000 in waitForNewConnection(5000, &timedOut).
CPP_TIMEOUT_ARGUMENTS = {
    "QTRY_VERIFY_WITH_TIMEOUT": -1,
    "QTRY_COMPARE_WITH_TIMEOUT": -1,
    "QTRY_VERIFY2_WITH_TIMEOUT": -1,
    "qWaitFor": -1,
    "waitForConnected": -1,
    "waitForDisconnected": -1,
    "waitForFinished": -1,
    "waitForBytesWritten": -1,
    "waitForReadyRead": -1,
    "waitForStarted": -1,
    "waitForNewConnection": 0,
}

# The QML TestCase waits, and which of their arguments is the timeout. The
# bound is not the last argument here: tryVerify may carry a message after it,
# and tryCompare's third argument is the expected value.
QML_TIMEOUT_ARGUMENTS = {
    "tryVerify": 1,
    "tryCompare": 3,
}

QML_CALL_RE = re.compile(r"\b(" + "|".join(QML_TIMEOUT_ARGUMENTS) + r")\b\s*\(")

# A numeric literal, with or without a sign, a base prefix, digit separators,
# a fraction or exponent, and an integer or float suffix.
NUMBER_RE = re.compile(
    r"^[+-]?(?:0[xX][0-9a-fA-F']+|0[bB][01']+|[0-9][0-9']*(?:\.[0-9']*)?(?:[eE][+-]?[0-9]+)?)[uUlLfF]*$"
)

RAW_PREFIXES = ("u8R", "uR", "UR", "LR", "R")


def raw_string_start(text, quote):
    """Return where a raw string literal beginning at quote starts, or None."""
    for prefix in RAW_PREFIXES:
        if text.endswith(prefix, 0, quote):
            start = quote - len(prefix)
            if start == 0 or not (text[start - 1].isalnum() or text[start - 1] == "_"):
                return start
    return None


def blank(text, start, end):
    """Spaces for text[start:end], with every newline kept in place."""
    return "".join("\n" if ch == "\n" else " " for ch in text[start:end])


def blank_comments_and_literals(text):
    """Blank comments and string and character literals, keeping newlines."""
    out = []
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            j = text.find("\n", i)
            j = n if j == -1 else j
            out.append(blank(text, i, j))
            i = j
        elif c == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            j = n if j == -1 else j + 2
            out.append(blank(text, i, j))
            i = j
        elif c == '"':
            start = raw_string_start(text, i)
            if start is not None:
                paren = text.find("(", i + 1)
                if paren == -1:
                    out.append(blank(text, i, n))
                    break
                terminator = ")" + text[i + 1:paren] + '"'
                j = text.find(terminator, paren + 1)
                j = n if j == -1 else j + len(terminator)
                out.append(blank(text, start, j))
                i = j
            else:
                j = i + 1
                while j < n:
                    if text[j] == "\\":
                        j += 2
                        continue
                    if text[j] == '"':
                        j += 1
                        break
                    if text[j] == "\n":
                        break
                    j += 1
                j = min(j, n)
                out.append(blank(text, i, j))
                i = j
        elif c == "'" and not (i > 0 and (text[i - 1].isalnum() or text[i - 1] == "_")):
            j = i + 1
            while j < n:
                if text[j] == "\\":
                    j += 2
                    continue
                if text[j] == "'":
                    j += 1
                    break
                if text[j] == "\n":
                    break
                j += 1
            j = min(j, n)
            out.append(blank(text, i, j))
            i = j
        else:
            out.append(c)
            i += 1
    return "".join(out)


def split_arguments(inner):
    """Split a call's argument text at the commas at its own depth."""
    args = []
    depth = 0
    start = 0
    for k, ch in enumerate(inner):
        if ch in "([{":
            depth += 1
        elif ch in ")]}":
            depth -= 1
        elif ch == "," and depth == 0:
            args.append(inner[start:k])
            start = k + 1
    args.append(inner[start:])
    return args


def call_arguments(clean, match):
    """Return the call's argument text, or None when the call is unbalanced."""
    open_paren = match.end() - 1
    depth = 0
    i = open_paren
    while i < len(clean):
        if clean[i] == "(":
            depth += 1
        elif clean[i] == ")":
            depth -= 1
            if depth == 0:
                break
        i += 1
    if i >= len(clean):
        return None
    return split_arguments(clean[open_paren + 1:i])


def find_bare_bounds(text):
    """Return (line, name, bound) for every call whose bound argument is a literal."""
    clean = blank_comments_and_literals(text)
    hits = []
    for match in CALL_RE.finditer(clean):
        args = call_arguments(clean, match)
        if args is None:
            # An unbalanced call is not read as one; nothing is guessed from it.
            continue
        index = CPP_TIMEOUT_ARGUMENTS[match.group(1)]
        if index >= len(args):
            continue
        bound = args[index].strip()
        if NUMBER_RE.match(bound):
            line = clean.count("\n", 0, match.start()) + 1
            hits.append((line, match.group(1), bound))
    return hits


def find_bare_qml_bounds(text):
    """Return (line, name, bound) for every QML wait whose timeout is a literal."""
    clean = blank_comments_and_literals(text)
    hits = []
    for match in QML_CALL_RE.finditer(clean):
        args = call_arguments(clean, match)
        if args is None:
            continue
        index = QML_TIMEOUT_ARGUMENTS[match.group(1)]
        if index >= len(args):
            continue
        bound = args[index].strip()
        if NUMBER_RE.match(bound):
            line = clean.count("\n", 0, match.start()) + 1
            hits.append((line, match.group(1), bound))
    return hits


def read_allowlist(path):
    """Return (allowed, problems): allowed maps a path to the count it may carry."""
    allowed = {}
    problems = []
    try:
        raw_lines = path.read_text(encoding="utf-8").splitlines()
    except OSError:
        return None, [f"{ALLOWLIST} could not be read"]
    for lineno, line in enumerate(raw_lines, 1):
        if not line.strip() or line.lstrip().startswith("#"):
            continue
        fields = line.split("\t")
        if len(fields) < 3:
            problems.append(f"{ALLOWLIST}:{lineno}: write the entry as path<TAB>count<TAB>reason")
            continue
        entry, count, reason = fields[0], fields[1], "\t".join(fields[2:]).strip()
        if not count.isdigit() or int(count) < 1:
            problems.append(f"{ALLOWLIST}:{lineno}: the count is not a positive number")
            continue
        if not reason:
            problems.append(f"{ALLOWLIST}:{lineno}: the entry gives no reason")
            continue
        if entry in allowed:
            problems.append(f"{ALLOWLIST}:{lineno}: {entry} already has an entry")
            continue
        allowed[entry] = int(count)
    return allowed, problems


def main():
    here = Path(__file__).resolve().parent
    try:
        root = subprocess.run(
            ["git", "-C", str(here / ".." / ".."), "rev-parse", "--show-toplevel"],
            capture_output=True,
            text=True,
            check=True,
        ).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        print("check-wait-bounds: not inside a git checkout", file=sys.stderr)
        return 2

    listed = subprocess.run(
        ["git", "-C", root, "ls-files", "-z", "--", *PATHS],
        capture_output=True,
        text=True,
    )
    if listed.returncode != 0:
        print("::error::git ls-files failed", file=sys.stderr)
        return 2
    files = [name for name in listed.stdout.split("\0") if name]

    # Nothing below is worth reading if the pathspec stops matching the tree:
    # an empty file list would leave the gate green over a tree it never read.
    if not files:
        print("::error::the pathspec matched no file -- the check would pass over a tree")
        print("it never read")
        return 1

    found = {}
    lines_by_file = {}
    for name in files:
        try:
            text = (Path(root) / name).read_text(encoding="utf-8", errors="replace")
        except OSError as error:
            print(f"::error::{name}: could not be read ({error})")
            return 2
        lines_by_file[name] = text.splitlines()
        if name.endswith(".qml"):
            hits = find_bare_qml_bounds(text)
        else:
            hits = find_bare_bounds(text)
        if hits:
            found[name] = hits

    allowed, problems = read_allowlist(Path(root) / ALLOWLIST)
    if allowed is None:
        for problem in problems:
            print(f"::error::{problem}")
        return 2

    bad = False
    for problem in problems:
        print(f"::error::{problem}")
        bad = True

    total = sum(len(hits) for hits in found.values())
    allowed_total = sum(allowed.values())
    for name in sorted(set(found) | set(allowed)):
        hits = found.get(name, [])
        want = allowed.get(name, 0)
        if len(hits) == want:
            continue
        bad = True
        if want == 0:
            print(f"::error::{name} has {len(hits)} wait(s) bounded by a bare number and no line in {ALLOWLIST}")
        else:
            print(f"::error::{name} has {len(hits)} wait(s) bounded by a bare number, where {ALLOWLIST} says {want}")
        for line, call, bound in hits:
            source = lines_by_file[name][line - 1].strip() if line - 1 < len(lines_by_file[name]) else ""
            print(f"    {name}:{line}: {call}() bound by {bound}: {source}")
        if len(hits) < want:
            print("    the entry is stale: lower the count, or drop it")

    if bad:
        print(f"::error::name the wait bound in its constant and put both readings in its comment")
        return 1

    cpp_files = sum(1 for name in files if not name.endswith(".qml"))
    qml_files = len(files) - cpp_files
    if total == 0:
        print(
            f"wait bounds: no bare numeric wait bound in {len(files)} test file(s) "
            f"({cpp_files} C++ sources and headers, {qml_files} QML tests)"
        )
    else:
        print(
            f"wait bounds: {total} bare numeric wait bound(s) in {len(found)} file(s), "
            f"against {allowed_total} allowed place(s); {len(files)} test file(s) read "
            f"({cpp_files} C++ sources and headers, {qml_files} QML tests)"
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
