#!/bin/bash
#
# The gate for the two spellings that AGENTS.md's "Fixed-width integers come
# from <cstdint>" section rules out: a width written with its bare name
# (uint16_t, which the standard only promises inside std), and a width written
# with Qt's own name (quint16, qint64, ...) anywhere other than the places
# where Qt hands the value back.
#
# Two checks rather than one because the two families have different
# exceptions. The bare family has none -- nothing in this tree may spell a
# width that way. The Qt family has the short list in
# .github/fixed-width-allowlist.txt, one line per file, and each line there
# names a place where the width is Qt's: a value its API hands back, or an
# argument whose type picks an overload.
#
# The allowlist is held both ways: a file carrying more Qt spellings than its
# line says turns this red, and so does a file carrying fewer, because an
# allowance that no longer matches anything is a permit nobody rereads. The
# count there is a reading this gate holds, rather than one that rots with the
# tree -- which is why it is written down at all.
#
# The pathspec covers the families the tree's sources live under,
# QMdmm*/src/* and QMdmm*/test/*, and the fuzz harness directory
# QMdmmCore/fuzz/* beside them, where fuzz_packet.cpp is built as a
# translation unit. The rest of that directory -- the corpus files and its
# CMakeLists.txt -- comes in too, because the glob is the directory; the file
# count is a guard that the pathspec still matches the tree, not a census of
# translation units. The group.cpp files under doc/ (doc/QMdmmCore/group.cpp
# and doc/QMdmmNetworking/group.cpp) carry the .cpp suffix and stay out of the
# pathspec on purpose: they are doxygen @defgroup pages, not translation units.
#
# Usage: check-fixed-width.sh bare|qt
# Run it from anywhere, inside the checkout or not: the tree is found from this
# script's own place rather than from the working directory, because the CI step
# that calls it runs from the directory the checkout was made into, which is one
# level above the repository.

set -uo pipefail

mode="${1:-all}"
case "$mode" in
    bare | qt | all) ;;
    *)
        echo "usage: $0 bare|qt" >&2
        exit 2
        ;;
esac

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd) || exit 2
root=$(git -C "$here/../.." rev-parse --show-toplevel) || {
    echo "check-fixed-width: not inside a git checkout" >&2
    exit 2
}
cd "$root" || exit 2

paths=('QMdmm*/src/*' 'QMdmm*/test/*' 'QMdmmCore/fuzz/*')
allowlist=.github/fixed-width-allowlist.txt

# A width is bare when the character in front of it is not part of a
# qualifier: the class leaves ':' out, so std::uint16_t is the spelling this
# asks for rather than one it reports. It leaves '_' out for the same reason,
# so a longer identifier that happens to end in one of these names is not
# reported either.
bare_pattern='(^|[^[:alnum:]_:])(u?int(8|16|32|64)_t)'

# Qt's spellings of the same widths. qsizetype is deliberately absent: it is
# the size type of Qt's containers, not one of these widths, and AGENTS.md
# says so in the same section.
qt_pattern='(^|[^A-Za-z0-9_])(qu?int(8|16|32|64)|qlonglong|qulonglong)([^A-Za-z0-9_]|$)'

# Nothing below is worth reading if the pathspec stops matching the tree: grep
# reports no match and no file alike, so a glob that has drifted would leave
# both checks green over a tree they never looked at.
file_count=$(git ls-files -- "${paths[@]}" | wc -l | tr -d ' ')
if [ "${file_count}" -eq 0 ]; then
    echo "::error::the pathspec matched no file -- both checks would pass over a tree"
    echo "they never read"
    exit 1
fi

# grep exits 1 for "no match" and above 1 for a failure, and they must not be
# read alike: no match is the answer wanted here, a failure is no answer.
grep_source() {
    local pattern=$1 hits rc
    hits=$(git grep -nE "$pattern" -- "${paths[@]}")
    rc=$?
    if [ "$rc" -gt 1 ]; then
        echo "::error::git grep failed with status ${rc}" >&2
        return 2
    fi
    printf '%s' "$hits"
}

check_bare() {
    local hits
    hits=$(grep_source "$bare_pattern") || return 1
    if [ -n "$hits" ]; then
        printf '%s\n' "$hits"
        echo "::error::a fixed-width integer is spelled with its bare name -- write"
        echo "std::uint16_t, and add #include <cstdint> to the unit that spells it"
        return 1
    fi
    echo "fixed-width: no bare fixed-width integer in ${file_count} source file(s)"
}

check_qt() {
    local hits
    hits=$(grep_source "$qt_pattern") || return 1
    {
        if [ -n "$hits" ]; then
            printf '%s\n' "$hits"
        fi
    } | awk -v allowlist="$allowlist" '
        function fail(text) {
            printf("::error::%s\n", text)
            bad = 1
        }
        BEGIN {
            allowed = 0
            lines = 0
            while ((getline line < allowlist) > 0) {
                lines++
                sub(/\r$/, "", line)
                if (line ~ /^[[:space:]]*(#|$)/) {
                    continue
                }
                tab = index(line, "\t")
                if (!tab) {
                    fail(sprintf("%s:%d: write the entry as path<TAB>count", allowlist, lines))
                    continue
                }
                path = substr(line, 1, tab - 1)
                rest = substr(line, tab + 1)
                tab = index(rest, "\t")
                if (tab) {
                    rest = substr(rest, 1, tab - 1)
                }
                if (rest !~ /^[0-9]+$/ || rest + 0 < 1) {
                    fail(sprintf("%s:%d: the count is not a positive number", allowlist, lines))
                    continue
                }
                if (path in want) {
                    fail(sprintf("%s:%d: %s already has an entry", allowlist, lines, path))
                    continue
                }
                want[path] = rest + 0
                allowed += rest + 0
            }
            close(allowlist)
            if (lines == 0) {
                fail(sprintf("%s lists no allowed place", allowlist))
            }
        }
        {
            colon = index($0, ":")
            if (!colon) {
                next
            }
            path = substr($0, 1, colon - 1)
            rest = substr($0, colon + 1)
            colon = index(rest, ":")
            if (!colon) {
                next
            }
            where = substr(rest, 1, colon - 1)
            text = substr(rest, colon + 1)
            if (!(path in got)) {
                files++
            }
            got[path]++
            total++
            found[path] = found[path] "\n    " path ":" where ": " text
        }
        END {
            for (path in want) {
                if ((path in got) && got[path] == want[path]) {
                    continue
                }
                message = sprintf("%s carries %d Qt spelling(s) of a width", path, got[path] + 0)
                message = message sprintf(", where the allowlist says %d", want[path])
                fail(message)
                if (found[path] != "") {
                    print found[path]
                }
                if (got[path] + 0 < want[path]) {
                    print "    the entry is stale: lower the count, or drop it"
                }
            }
            for (path in got) {
                if (path in want) {
                    continue
                }
                fail(sprintf("%s uses a Qt spelling of a width and has no line in %s",
                             path, allowlist))
                print found[path]
            }
            printf("fixed-width: %d Qt spelling(s) of a width in %d file(s), against %d allowed place(s)\n",
                   total + 0, files + 0, allowed + 0)
            exit bad
        }
    '
}

status=0
case "$mode" in
    bare) check_bare || status=1 ;;
    qt) check_qt || status=1 ;;
    all)
        check_bare || status=1
        check_qt || status=1
        ;;
esac
exit "$status"
