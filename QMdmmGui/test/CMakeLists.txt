# SPDX-License-Identifier: AGPL-3.0-or-later
# GUI smoke test (Qt Quick Test). Exercises the QMdmmGameClient bridge (the
# C++/QML glue used by the "local game" mode) and the QML scenes' interaction
# wiring at runtime, where the GUI currently has only static verification.
#
# QMdmmGameClient lives in the QMdmmGui *executable*, not a linkable library, so
# its source is compiled straight into this test target.

add_custom_target(QMdmmGui_Test)
if (BUILD_TESTING)
    set_target_properties(QMdmmGui_Test PROPERTIES EXCLUDE_FROM_ALL false)
endif()

add_executable(tst_qmdmmgui6 EXCLUDE_FROM_ALL
    tst_qmdmmgui.cpp
    ../src/gameclient.h
    ../src/gameclient.cpp
)
add_dependencies(QMdmmGui_Test tst_qmdmmgui6)

# The paths the bridge resolves for the local game's server and bot (see
# QMdmmGameClient::setProgramPaths) are read back by the test cases, so both programs have to
# be there when the tests run -- which is next to the test, as the build lays them out.
add_dependencies(tst_qmdmmgui6 QMdmmServer6 QMdmmBot6)

# A stand-in for a bot: a program that leaves with code 0 at once, which is what a bot's own
# exit looks like once the match it played is over (see botstandin.cpp). The seats a local game
# fills are watched by the bridge, and the half worth a case of its own -- a seat that went home
# rather than one that failed -- is reached by handing the bridge this program instead of a bot.
add_executable(botstandin6 EXCLUDE_FROM_ALL botstandin.cpp)
add_dependencies(QMdmmGui_Test botstandin6)
add_dependencies(tst_qmdmmgui6 botstandin6)

target_link_libraries(tst_qmdmmgui6
    PUBLIC QMdmm6::Core
           QMdmm6::Networking
           Qt6::Qml
           Qt6::Quick
)
if (BUILD_TESTING)
    target_link_libraries(tst_qmdmmgui6 PUBLIC Qt6::QuickTest)
endif()

set_target_properties(tst_qmdmmgui6 PROPERTIES
    AUTOMOC ON
    AUTOUIC ON
    AUTORCC ON
)

# QMdmmGameClient is declared in src/, next to the target's own test entry point.
target_include_directories(tst_qmdmmgui6 PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")

# Qt Quick Test discovers the tst_*.qml cases in this directory.
target_compile_definitions(tst_qmdmmgui6 PRIVATE
    "QUICK_TEST_SOURCE_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}\""
    # Resolved by the build system, so the case that hands the bridge a stand-in bot does not
    # have to guess the output directory, the version suffix or the platform's own file name.
    "QMDMM_STANDIN_BOT=\"$<TARGET_FILE:botstandin6>\""
)

# What a failing case leaves behind has to be a file. The test's own output does not reach the
# CI log on every runner -- the Windows probe writes it nowhere -- while a junit report does,
# and the report carries the case name and quotes its message. This is the same report the
# shared test main writes for the other suites (see QMdmmCore/test/test.cpp). The Qt major
# version comes from Qt6_VERSION_MAJOR, since this test has no shared main to take it from. The
# second -o keeps the plain reading on stdout as well: naming any -o suppresses it, and the
# runners whose logs do carry the plain one should keep it.
add_test(NAME "QMdmmGui - gui smoke - Qt6" COMMAND tst_qmdmmgui6 "-o" "-,txt" "-o" "tst_QMdmmGuiSmoke${Qt6_VERSION_MAJOR}.xml,junitxml")

# The application itself, which the smoke test above cannot reach: it drives the QML
# scenes, while main() and MainWindow's constructor only run in the program. MainWindow
# is compiled in here the way QMdmmGameClient is -- both live in the executable rather
# than in a library -- and main() is reached by running the built executable, the way
# the command-line cases of QMdmmBot and QMdmmServer reach theirs.
add_executable(tst_qmdmmguiapp6 EXCLUDE_FROM_ALL
    tst_qmdmmguiapp.cpp
    ../src/mainwindow.h
    ../src/mainwindow.cpp
    ../src/gameclient.h
    ../src/gameclient.cpp
)
add_dependencies(QMdmmGui_Test tst_qmdmmguiapp6)

# The executable under test is the subject of the command-line case, so it has to be
# built before this target is run.
add_dependencies(tst_qmdmmguiapp6 QMdmm6)

# This one builds a widget, so it needs an application object rather than the
# QGuiApplication the smoke test runs under.
target_link_libraries(tst_qmdmmguiapp6
    PUBLIC QMdmm6::Core
           QMdmm6::Networking
           Qt6::Qml
           Qt6::Quick
           Qt6::Widgets
           Qt6::QuickWidgets
)
if (BUILD_TESTING)
    target_link_libraries(tst_qmdmmguiapp6 PUBLIC Qt6::Test)
endif()

set_target_properties(tst_qmdmmguiapp6 PROPERTIES
    AUTOMOC ON
    AUTOUIC ON
    AUTORCC ON
)

# mainwindow.h and gameclient.h are declared in src/, next to their sources.
target_include_directories(tst_qmdmmguiapp6 PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")

# Resolved by the build system, so the case does not have to guess the output directory,
# the version suffix or the bundle this program is laid out as.
target_compile_definitions(tst_qmdmmguiapp6 PRIVATE
    "QMDMMGUI_EXECUTABLE=\"$<TARGET_FILE:QMdmm6>\""
    # The scenes themselves, for the case that reads them as text: they are loaded from the
    # source tree by the smoke test, and nothing in the build carries the size each text is drawn
    # at, so the case that holds texts to naming a size has to read the sources.
    "QMDMMGUI_QML_DIR=\"${CMAKE_CURRENT_SOURCE_DIR}/../qml\""
)

# The same reading arrangement as the smoke test above.
add_test(NAME "QMdmmGui - application - Qt6" COMMAND tst_qmdmmguiapp6 "-o" "-,txt" "-o" "tst_QMdmmGuiApp${Qt6_VERSION_MAJOR}.xml,junitxml")

# See the note in QMdmmCore/test/CMakeLists.txt for how the bound is chosen. The smoke test
# drives whole games: across the cells of run 48058348968 it reads 48.81 s (ubuntu-latest
# MinSizeRel) to 308.53 s (windows-latest Debug), so six times the slowest rounds up to
# 1860 s. The application suite reads about 5 s here and 3.79 s (ubuntu-latest Release) to
# 5.71 s (macos-latest MinSizeRel) across the cells of run 50346190677: its cases run the
# built program (the usage print and the probe run that raises the window and leaves at the
# first frame), build the window directly, or read the scene sources. Six times the slowest
# is 34.26 s, but the suite also holds waits of its own: the RecordPlaysWithinMs waits in
# tst_qmdmmguiapp.cpp (in theWindow_drivesThePaceOfARecord and
# theWindow_playsARecordAtThePaceItWasWritten) and the runGui calls made by the usage-print
# case (help_printsTheUsageAndExitsZero) and the probe-run case
# (theStartup_reachesTheViewWithoutWarningsFromTheBindings), each bounded by the start and
# exit timeouts runGui hands it and counted once per call, as the note in
# QMdmmCore/test/CMakeLists.txt says. A wait that expires has to fail its case by name before the
# suite's own bound kills ctest, so the bound is the sum of them rounded up to a whole
# minute: 360 s. The waits that sum counts are the named waits of the C++ test translation
# unit; a QML wait() is a fixed sleep rather than a wait for an event, and is not counted.
set_tests_properties("QMdmmGui - gui smoke - Qt6" PROPERTIES TIMEOUT 1860)
set_tests_properties("QMdmmGui - application - Qt6" PROPERTIES TIMEOUT 360)

# To prevent initializing a real display in headless CI run, recognize the CI
# environment variable.
# As far as I know both GitHub Actions and Jenkins set this environment variable.
if (( DEFINED ENV{CI} ) AND "$ENV{CI}")
    set_tests_properties(
        "QMdmmGui - gui smoke - Qt6"
        "QMdmmGui - application - Qt6"
        PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software"
    )
endif()
