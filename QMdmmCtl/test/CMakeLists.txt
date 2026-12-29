# SPDX-License-Identifier: AGPL-3.0-or-later
# QMdmmCtl tests (QtTest).
#
# The program under test is an executable, and what it does is ask a second executable a question
# over a socket -- so every case drives both as child processes and reads what a caller outside them
# can see: the exit status and the two streams. Nothing of either program is linked in here.
#
# The server is the far end of the question. It is configured Networking-then-Server-then-Bot-then-
# Ctl, so by the time this target exists, the server's own executable does too.

add_custom_target(QMdmmCtl_Test)
if (BUILD_TESTING)
    set_target_properties(QMdmmCtl_Test PROPERTIES EXCLUDE_FROM_ALL false)
endif()

add_executable(tst_qmdmmctl6 EXCLUDE_FROM_ALL
    tst_qmdmmctl.cpp
)
add_dependencies(QMdmmCtl_Test tst_qmdmmctl6)

# Both programs are the subject of the cases: the one that is run and the one it asks.
add_dependencies(tst_qmdmmctl6 QMdmmCtl6 QMdmmServer6)

target_link_libraries(tst_qmdmmctl6
    PUBLIC Qt6::Core
           Qt6::Network
)
if (BUILD_TESTING)
    target_link_libraries(tst_qmdmmctl6 PUBLIC Qt6::Test)
endif()

set_target_properties(tst_qmdmmctl6 PROPERTIES
    AUTOMOC ON
)

# Resolved by the build system, so the cases do not have to guess the output directory or the
# version suffix either executable carries.
target_compile_definitions(tst_qmdmmctl6 PRIVATE
    "QMDMMCTL_EXECUTABLE=\"$<TARGET_FILE:QMdmmCtl6>\""
    "QMDMMSERVER_EXECUTABLE=\"$<TARGET_FILE:QMdmmServer6>\""
)

# Two of the cases hold the ways a run can end without a snapshot to one list: the messages the
# program writes, the reasons this suite looks for, and the clauses doc/command-line.md devotes to
# them. Both of those files are read as text -- the program is not linked into this target, and the
# page is not a build input at all -- so their paths are named here rather than the cases guessing
# at them, the same treatment the server's suite gives its own source and page.
target_compile_definitions(tst_qmdmmctl6 PRIVATE
    "QMDMMCTL_SOURCE=\"${CMAKE_CURRENT_SOURCE_DIR}/../src/main.cpp\""
    "QMDMM_COMMAND_LINE_DOC=\"${PROJECT_SOURCE_DIR}/doc/command-line.md\""
)

# The junit report is what a failing case leaves behind when the plain output does not reach the CI
# log; the second -o keeps the plain reading on stdout as well. Same shape as the server's suite.
add_test(NAME "QMdmmCtl - ctl cli - Qt6" COMMAND tst_qmdmmctl6 "-o" "-,txt" "-o" "tst_QMdmmCtlCli${Qt6_VERSION_MAJOR}.xml,junitxml")

# See the note in QMdmmCore/test/CMakeLists.txt for how the bound is chosen. The cases drive
# short-lived processes and socket exchanges, so the waits the suite runs are the larger: the
# helpers are counted once per call the cases write for them, and that sum, rounded up to a
# whole minute, is the bound below. check-wait-bounds.py prints the sum beside this bound.
set_tests_properties("QMdmmCtl - ctl cli - Qt6" PROPERTIES TIMEOUT 1680)
