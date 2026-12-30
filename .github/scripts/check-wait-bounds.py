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
# The second arm of the gate holds each suite's TIMEOUT, in the
# QMdmm*/test/CMakeLists.txt files, above the waits the suite's C++ test
# sources name. The sum is worked out as the note in
# QMdmmCore/test/CMakeLists.txt defines it: a wait written in a case counts
# once, and a wait written in a helper counts once for every call the suite
# writes for that helper, bounded by the timeout that call hands in or by the
# helper's default where the call leaves it out. A wait that names no bound of
# the suite's -- a call left on the library's default, or a bound a helper cuts
# from the deadline it was handed -- is not counted, and neither is a wait in a
# QML test.
# The suites are read from the CMakeLists files the way CMake declares them
# (add_executable, target_sources, add_test, set_tests_properties,
# string(MAKE_C_IDENTIFIER) and the helper functions the module files wrap them
# in), so a suite declared the same way is picked up without editing this
# script. Each suite is printed beside its sum, and a suite whose sum reaches
# its TIMEOUT, one that names no TIMEOUT, a wait whose bound is neither a named
# constant nor a parameter nor a local cut from a deadline, or a test source
# holding waits that belongs to no suite turns the gate red.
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


CMAKE_SUITE_FILES = "QMdmm*/test/CMakeLists.txt"
TEST_CPP_PATHS = ("QMdmm*/test/*.cpp", "QMdmm*/test/*.h")

# A constexpr integer the suite can name a bound with, and the more general
# local declaration that marks a name as cut from a deadline inside a helper.
C_TYPE_WORDS = r"(?:int|qsizetype|qint64|qint32|unsigned|std::\w+|auto)"
CONSTEXPR_RE = re.compile(
    r"\b(?:static\s+)?constexpr\s+" + C_TYPE_WORDS + r"\s+(\w+)\s*=\s*([^;]+);"
)

KEYWORDS = {
    "if", "for", "while", "switch", "catch", "else", "return", "sizeof",
    "decltype", "alignof", "static_assert", "do", "try",
}


def number_value(text):
    """Return the value of a numeric literal, or None when the text is not one."""
    body = text.strip()
    if not NUMBER_RE.match(body):
        return None
    sign = -1.0 if body.startswith("-") else 1.0
    unsigned = body.lstrip("+-").replace("'", "")
    lowered = unsigned.lower()
    try:
        if lowered.startswith("0x"):
            digits = unsigned[2:]
            for suffix in "uUlL":
                digits = digits.rstrip(suffix)
            return sign * float(int(digits, 16))
        if lowered.startswith("0b"):
            digits = unsigned[2:]
            for suffix in "uUlL":
                digits = digits.rstrip(suffix)
            return sign * float(int(digits, 2))
    except ValueError:
        return None
    for suffix in "uUlLfF":
        unsigned = unsigned.rstrip(suffix)
    try:
        return sign * float(unsigned)
    except ValueError:
        return None


def format_seconds(milliseconds):
    """Write a millisecond reading as seconds with no trailing zero."""
    seconds = milliseconds / 1000.0
    if seconds == int(seconds):
        return str(int(seconds))
    return f"{seconds:.1f}"


def cmake_strip_comments(text):
    """Blank the CMake comment text outside quoted arguments."""
    out = []
    index = 0
    length = len(text)
    while index < length:
        char = text[index]
        if char == "#":
            end = text.find("\n", index)
            index = length if end == -1 else end
        elif char == '"':
            end = index + 1
            while end < length:
                if text[end] == "\\":
                    end += 2
                    continue
                if text[end] == '"':
                    end += 1
                    break
                end += 1
            out.append(text[index:end])
            index = end
        else:
            out.append(char)
            index += 1
    return "".join(out)


def cmake_skip_string(text, quote):
    """Return where a quoted CMake argument that starts at quote ends."""
    end = quote + 1
    while end < len(text):
        if text[end] == "\\":
            end += 2
            continue
        if text[end] == '"':
            return end + 1
        end += 1
    return len(text)


def cmake_split_arguments(text):
    """Split the inside of a CMake command into its arguments."""
    arguments = []
    index = 0
    length = len(text)
    while index < length:
        char = text[index]
        if char in " \t\r\n":
            index += 1
            continue
        if char == '"':
            end = index + 1
            buffer = []
            while end < length:
                if text[end] == "\\" and end + 1 < length:
                    buffer.append(text[end + 1])
                    end += 2
                    continue
                if text[end] == '"':
                    break
                buffer.append(text[end])
                end += 1
            arguments.append("".join(buffer))
            index = end + 1
            continue
        end = index
        while end < length and text[end] not in " \t\r\n":
            end += 1
        arguments.append(text[index:end])
        index = end
    return arguments


def cmake_commands(text):
    """Return the commands of a CMake file as (name, arguments) pairs."""
    text = cmake_strip_comments(text)
    commands = []
    index = 0
    length = len(text)
    while index < length:
        char = text[index]
        if char in " \t\r\n":
            index += 1
            continue
        if char == '"':
            index = cmake_skip_string(text, index)
            continue
        if not (char.isalpha() or char == "_"):
            index += 1
            continue
        end = index
        while end < length and (text[end].isalnum() or text[end] == "_"):
            end += 1
        name = text[index:end]
        after = end
        while after < length and text[after] in " \t\r\n":
            after += 1
        if after >= length or text[after] != "(":
            index = end
            continue
        depth = 0
        cursor = after
        while cursor < length:
            if text[cursor] == '"':
                cursor = cmake_skip_string(text, cursor)
                continue
            if text[cursor] == "(":
                depth += 1
            elif text[cursor] == ")":
                depth -= 1
                if depth == 0:
                    break
            cursor += 1
        commands.append((name, cmake_split_arguments(text[after + 1:cursor])))
        index = cursor + 1
    return commands


def read_suites(root):
    """Return (suites, problems) read from the QMdmm*/test/CMakeLists.txt files.

    A suite maps its ctest name to its ctest sources (test files relative to
    the repository root) and its TIMEOUT in seconds, when the file gives one.
    """
    suites = {}
    targets = {}
    problems = []
    for cmake_file in sorted(root.glob(CMAKE_SUITE_FILES)):
        directory = cmake_file.parent
        commands = cmake_commands(cmake_file.read_text(encoding="utf-8"))
        functions = {}
        index = 0
        while index < len(commands):
            name, arguments = commands[index]
            if name == "function" and arguments:
                body = []
                following = index + 1
                while following < len(commands) and commands[following][0] != "endfunction":
                    body.append(commands[following])
                    following += 1
                functions[arguments[0]] = (arguments[1:], body)
                index = following + 1
                continue
            index += 1

        def substitute(text, environment):
            return re.sub(
                r"\$\{(\w+)\}",
                lambda match: environment.get(match.group(1), match.group(0)),
                text,
            )

        def run(block, environment):
            index = 0
            while index < len(block):
                name, arguments = block[index]
                if name == "function":
                    following = index + 1
                    while following < len(block) and block[following][0] != "endfunction":
                        following += 1
                    index = following + 1
                    continue
                arguments = [substitute(argument, environment) for argument in arguments]
                if name in functions:
                    parameters, body = functions[name]
                    inner = dict(environment)
                    for position, parameter in enumerate(parameters):
                        inner[parameter] = arguments[position] if position < len(arguments) else ""
                    run(body, inner)
                elif name == "string" and "MAKE_C_IDENTIFIER" in arguments:
                    at = arguments.index("MAKE_C_IDENTIFIER")
                    if at + 2 < len(arguments):
                        environment[arguments[at + 2]] = re.sub(r"[^A-Za-z0-9_]", "_", arguments[at + 1])
                elif name == "add_executable" and arguments:
                    target = arguments[0]
                    sources = [a for a in arguments[1:] if a not in ("EXCLUDE_FROM_ALL", "WIN32", "MACOSX_BUNDLE")]
                    targets[target] = (directory, list(sources))
                elif name == "target_sources" and arguments:
                    target = arguments[0]
                    extra = [a for a in arguments[1:] if a not in ("PRIVATE", "PUBLIC", "INTERFACE")]
                    targets.setdefault(target, (directory, []))[1].extend(extra)
                elif name == "add_test" and len(arguments) >= 4 and arguments[0] == "NAME" and arguments[2] == "COMMAND":
                    suites[arguments[1]] = {"command": arguments[3], "timeout": None}
                elif name == "set_tests_properties" and "PROPERTIES" in arguments:
                    split = arguments.index("PROPERTIES")
                    names = arguments[:split]
                    pairs = arguments[split + 1:]
                    for position in range(0, len(pairs) - 1, 2):
                        if pairs[position] != "TIMEOUT":
                            continue
                        for suite in names:
                            entry = suites.setdefault(suite, {"command": None, "timeout": None})
                            entry["timeout"] = pairs[position + 1]
                index += 1

        run(commands, {})

    for name, suite in suites.items():
        suite["sources"] = []
        entry = targets.get(suite["command"])
        if entry is None:
            problems.append(f"{name}: the suite names no executable target this gate can read")
            continue
        directory, sources = entry
        for source in sources:
            path = (directory / source).resolve()
            try:
                relative = path.relative_to(root).as_posix()
            except ValueError:
                continue
            if re.fullmatch(r"QMdmm[^/]*/test/[^/]+\.(?:cpp|h)", relative) and relative not in suite["sources"]:
                suite["sources"].append(relative)
    return suites, problems


def parse_parameters(text):
    """Return [(name, default text or None)] for a C++ parameter list."""
    parameters = []
    for part in split_arguments(text):
        part = part.strip()
        if not part:
            continue
        declaration, has_default, default = part.partition("=")
        match = re.search(r"([A-Za-z_]\w*)\s*$", declaration.strip())
        if match is None:
            continue
        parameters.append((match.group(1), default.strip() if has_default else None))
    return parameters


def matching_brace(clean, open_index):
    """Return the index of the brace matching the one at open_index."""
    depth = 0
    for index in range(open_index, len(clean)):
        if clean[index] == "{":
            depth += 1
        elif clean[index] == "}":
            depth -= 1
            if depth == 0:
                return index
    return len(clean) - 1


def parse_functions(clean):
    """Return the functions defined in a blanked source: name, parameters, body span."""
    functions = []
    index = 0
    length = len(clean)
    while index < length:
        if clean[index] != "{":
            index += 1
            continue
        back = index - 1
        parens = 0
        brackets = 0
        while back >= 0:
            char = clean[back]
            if char == ")":
                parens += 1
            elif char == "(":
                parens -= 1
            elif char == "]":
                brackets += 1
            elif char == "[":
                brackets -= 1
            elif parens == 0 and brackets == 0 and char in ";{}":
                break
            back -= 1
        header = clean[back + 1:index].strip()
        while True:
            qualifier = re.search(r"\b(const|override|final|noexcept|volatile|mutable)\s*$", header)
            if qualifier:
                header = header[:qualifier.start()].strip()
                continue
            if header.endswith("&"):
                header = header[:-1].strip()
                continue
            break
        if not header.endswith(")"):
            index += 1
            continue
        depth = 0
        open_paren = len(header) - 1
        while open_paren >= 0:
            if header[open_paren] == ")":
                depth += 1
            elif header[open_paren] == "(":
                depth -= 1
                if depth == 0:
                    break
            open_paren -= 1
        before = header[:open_paren]
        match = re.search(r"([~(]?\w[\w:~]*)\s*$", before)
        if match is None:
            index += 1
            continue
        name = match.group(1)
        prefix = before[:match.start()].rstrip()
        if (
            (prefix.endswith(":") and not prefix.endswith("::"))
            or prefix.endswith(",")
            or name in KEYWORDS
            or name.split("::")[-1] in KEYWORDS
            or prefix.endswith("~")
            or name.startswith("~")
        ):
            index += 1
            continue
        end = matching_brace(clean, index)
        functions.append(
            {
                "name": name,
                "parameters": parse_parameters(header[open_paren + 1:-1]),
                "body_start": index,
                "body_end": end,
            }
        )
        index = end + 1
    return functions


def file_wait_cost(name, text):
    """Return (milliseconds, problems) the waits of one C++ test source add up to.

    A wait written in a case counts once; a wait written in a helper counts
    once for every call written for that helper in the file, with the bound
    that call hands in (the helper's default where the call leaves it out).
    """
    clean = blank_comments_and_literals(text)
    functions = parse_functions(clean)
    spans = [(function["body_start"], function["body_end"]) for function in functions]

    def enclosing(position):
        """The functions whose body holds position, innermost first."""
        holders = [
            function
            for function in functions
            if function["body_start"] <= position <= function["body_end"]
        ]
        holders.sort(key=lambda function: function["body_end"] - function["body_start"])
        return holders

    def innermost(position):
        holders = enclosing(position)
        return holders[0] if holders else None

    file_constants = {}
    for match in CONSTEXPR_RE.finditer(clean):
        if any(start <= match.start() <= end for start, end in spans):
            continue
        value = number_value(match.group(2))
        if value is not None:
            file_constants[match.group(1)] = value

    def local_constant(function, position, wanted):
        """The last numeric constexpr named wanted declared in function before position."""
        found = None
        for match in CONSTEXPR_RE.finditer(clean, function["body_start"], position):
            if match.group(1) != wanted:
                continue
            value = number_value(match.group(2))
            if value is not None:
                found = value
        return found

    def local_declaration(function, position, wanted):
        pattern = re.compile(
            r"\b(?:const\s+|static\s+)?" + C_TYPE_WORDS + r"\s+" + re.escape(wanted) + r"\b\s*(?:=|;)"
        )
        return pattern.search(clean, function["body_start"], position) is not None

    def call_occurrences(target):
        """Each call written for target in the file, as (site position, call match)."""
        pattern = re.compile(r"\b" + re.escape(target) + r"\s*\(")
        found = {}
        for function in functions:
            for match in pattern.finditer(clean, function["body_start"], function["body_end"] + 1):
                if match.start() not in found:
                    found[match.start()] = match
        return sorted(found.items())

    problems = []

    for function in functions:
        waits = []
        for match in CALL_RE.finditer(clean, function["body_start"], function["body_end"] + 1):
            if innermost(match.start()) is not function:
                continue
            arguments = call_arguments(clean, match)
            if arguments is None:
                continue
            index = CPP_TIMEOUT_ARGUMENTS[match.group(1)]
            if index >= len(arguments):
                continue
            bound = arguments[index].strip()
            if not bound:
                continue
            line = clean.count("\n", 0, match.start()) + 1
            value = number_value(bound)
            if value is not None:
                waits.append(("value", value))
                continue
            if not re.fullmatch(r"[A-Za-z_]\w*", bound):
                problems.append(
                    f"{name}:{line}: {match.group(1)}() is bounded by `{bound}`, which is not a named constant or a parameter"
                )
                continue
            local = local_constant(function, match.start(), bound)
            if local is not None:
                waits.append(("value", local))
                continue
            parameters = [parameter for parameter, _ in function["parameters"]]
            if bound in parameters:
                waits.append(("parameter", parameters.index(bound), line, match.group(1)))
                continue
            if bound in file_constants:
                waits.append(("value", file_constants[bound]))
                continue
            if local_declaration(function, match.start(), bound):
                waits.append(("deadline", bound))
                continue
            problems.append(
                f"{name}:{line}: {match.group(1)}() is bounded by `{bound}`, which is not a named constant or a parameter"
            )
        function["waits"] = waits

    resolving = set()
    parameter_cache = {}

    def parameter_values(function, parameter_index):
        """The values a helper's parameter takes, one per call written for it."""
        key = (id(function), parameter_index)
        if key in parameter_cache:
            return parameter_cache[key]
        if key in resolving:
            return None, f"{function['name']}() hands its `{function['parameters'][parameter_index][0]}` back to itself"
        resolving.add(key)
        parameter = function["parameters"][parameter_index][0]
        result = []
        problem = None
        occurrences = call_occurrences(function["name"])
        if not occurrences:
            default = function["parameters"][parameter_index][1]
            if default is None:
                problem = f"{function['name']}() is called with no arguments and `{parameter}` has no default"
            else:
                values, problem = argument_values(default, function, function["body_start"])
                if values is not None:
                    result.extend(values)
        else:
            for position, match in occurrences:
                arguments = call_arguments(clean, match) or []
                text = arguments[parameter_index].strip() if parameter_index < len(arguments) else ""
                if not text:
                    default = function["parameters"][parameter_index][1]
                    if default is None:
                        line = clean.count("\n", 0, position) + 1
                        problem = f"{name}:{line}: its call to {function['name']}() leaves out `{parameter}`, which has no default"
                        break
                    text = default
                    holders = [function]
                    site = function["body_start"]
                else:
                    holders = enclosing(position)
                    site = position
                values, problem = argument_values(text, holders, site)
                if values is None:
                    break
                result.extend(values)
        resolving.discard(key)
        parameter_cache[key] = (None, problem) if problem is not None else (result, None)
        return parameter_cache[key]

    def argument_values(text, holders, site):
        """The values an argument text can take where it is written."""
        text = text.strip()
        literal = number_value(text)
        if literal is not None:
            return [literal], None
        if not re.fullmatch(r"[A-Za-z_]\w*", text):
            return None, f"`{text}` is not a constant, a parameter or a literal"
        for holder in holders:
            local = local_constant(holder, site, text)
            if local is not None:
                return [local], None
        if holders:
            innermost_holder = holders[0]
            parameters = [parameter for parameter, _ in innermost_holder["parameters"]]
            if text in parameters:
                return parameter_values(innermost_holder, parameters.index(text))
        if text in file_constants:
            return [file_constants[text]], None
        return None, f"`{text}` is not a constant, a parameter or a literal"

    total = 0.0
    for function in functions:
        if not function["waits"]:
            continue
        occurrences = call_occurrences(function["name"])
        weight = max(1, len(occurrences))
        for wait in function["waits"]:
            kind = wait[0]
            if kind == "value":
                total += wait[1] * weight
            elif kind == "deadline":
                continue
            else:
                parameter_index, line, call = wait[1], wait[2], wait[3]
                values, problem = parameter_values(function, parameter_index)
                if problem is not None:
                    parameter = function["parameters"][parameter_index][0]
                    problems.append(
                        f"{name}:{line}: {call}() is bounded by parameter `{parameter}`, which does not resolve: {problem}"
                    )
                    continue
                total += sum(values)
    return total, problems


def check_suite_bounds(root):
    """Hold each suite's TIMEOUT above the waits its C++ test sources name."""
    suites, problems = read_suites(root)
    bad = False
    for problem in problems:
        print(f"::error::{problem}")
        bad = True
    if not suites:
        print(f"::error::no suite is declared in {CMAKE_SUITE_FILES} -- the check would pass over a tree")
        print("it never read")
        return 1

    costs = {}
    file_problems = []
    for suite in suites.values():
        for source in suite["sources"]:
            if source in costs:
                continue
            try:
                text = (root / source).read_text(encoding="utf-8", errors="replace")
            except OSError as error:
                costs[source] = (0.0, [])
                file_problems.append(f"{source}: could not be read ({error})")
                continue
            costs[source] = file_wait_cost(source, text)
            file_problems.extend(costs[source][1])
    for problem in sorted(set(file_problems)):
        print(f"::error::{problem}")
        bad = True

    for name in sorted(suites):
        suite = suites[name]
        timeout = suite["timeout"]
        if not suite["sources"]:
            print(f"::error::{name}: names no C++ test source this gate can read")
            bad = True
            continue
        total = sum(costs[source][0] for source in suite["sources"])
        if timeout is None or not str(timeout).isdigit():
            print(f"::error::{name}: names no TIMEOUT beside its waits ({format_seconds(total)} s)")
            bad = True
            continue
        timeout = int(timeout)
        print(f"  {name}: waits {format_seconds(total)} s vs TIMEOUT {timeout} s")
        if total >= timeout * 1000.0:
            print(
                f"::error::{name}: the waits its sources name add up to {format_seconds(total)} s, "
                f"reaching or passing its TIMEOUT of {timeout} s"
            )
            bad = True

    claimed = set()
    for suite in suites.values():
        claimed.update(suite["sources"])
    listed = subprocess.run(
        ["git", "-C", str(root), "ls-files", "-z", "--", *TEST_CPP_PATHS],
        capture_output=True,
        text=True,
    )
    if listed.returncode != 0:
        print("::error::git ls-files failed", file=sys.stderr)
        return 2
    for relative in [name for name in listed.stdout.split("\0") if name]:
        if relative in claimed:
            continue
        text = (root / relative).read_text(encoding="utf-8", errors="replace")
        if CALL_RE.search(blank_comments_and_literals(text)):
            print(f"::error::{relative}: its waits belong to no suite declared in {CMAKE_SUITE_FILES}")
            bad = True

    if bad:
        print("::error::a suite's TIMEOUT must sit above the waits its sources name")
        return 1
    print(f"wait bounds: {len(suites)} suite(s) hold their TIMEOUT above the waits their sources name")
    return 0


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
    return check_suite_bounds(Path(root))


if __name__ == "__main__":
    sys.exit(main())
