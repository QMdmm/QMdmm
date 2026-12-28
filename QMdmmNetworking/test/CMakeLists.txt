# SPDX-License-Identifier: AGPL-3.0-or-later

add_custom_target(QMdmmNetworking_Test)
if (BUILD_TESTING)
    set_target_properties(QMdmmNetworking_Test PROPERTIES
        EXCLUDE_FROM_ALL false
    )
endif()

function(add_qmdmmnetworking_test TEST_SOURCE TEST_TIMEOUT)
    string(MAKE_C_IDENTIFIER "${TEST_SOURCE}" TEST_TARGET_EXECUTABLE)

    if (Qt6_FOUND)
        add_executable("tst_qmdmmnetworking_${TEST_TARGET_EXECUTABLE}6" EXCLUDE_FROM_ALL ${TEST_SOURCE} test.cpp test.h)
        add_dependencies(QMdmmNetworking_Test "tst_qmdmmnetworking_${TEST_TARGET_EXECUTABLE}6")
        target_link_libraries("tst_qmdmmnetworking_${TEST_TARGET_EXECUTABLE}6" PUBLIC QMdmm6::Networking)
        if (BUILD_TESTING)
            target_link_libraries("tst_qmdmmnetworking_${TEST_TARGET_EXECUTABLE}6" PUBLIC Qt6::Test)
        endif()
        set_target_properties("tst_qmdmmnetworking_${TEST_TARGET_EXECUTABLE}6" PROPERTIES AUTOMOC ON AUTOUIC ON AUTORCC ON)
        add_test(NAME "QMdmmNetworking - ${TEST_SOURCE} - Qt6" COMMAND "tst_qmdmmnetworking_${TEST_TARGET_EXECUTABLE}6")

        # See the note in QMdmmCore/test/CMakeLists.txt for how the bound is chosen: six times
        # the slowest reading the case has across the CI cells, rounded up to a whole minute,
        # with a one-minute floor. Here the value is an argument rather than a constant, so a
        # case added below has to declare its own.
        set_tests_properties("QMdmmNetworking - ${TEST_SOURCE} - Qt6" PROPERTIES TIMEOUT ${TEST_TIMEOUT})
    endif()
endfunction()

# Across the cells of run 50291959441 the networked-gameplay suite reads 48.40 s
# (windows-latest Debug) to 65.03 s (macos-latest MinSizeRel), so six times the slowest is
# 390.18 s, which rounds up to 420 s. The suite also holds waits of its own, and they add up
# to 1724.5 s, which rounds up to 1740 s; that sum is the larger, and it is the bound below.
add_qmdmmnetworking_test(tst_qmdmmnetworking.cpp 1740)
# The transcript unit lives in src/ and is private to the module, so this suite compiles it beside
# the case rather than linking against an export it would not have -- the same way the case below
# does. The cases read the records the games below write and hold them against what went over the
# wire, which takes the line format of the record with it.
target_sources(tst_qmdmmnetworking_tst_qmdmmnetworking_cpp6 PRIVATE ../src/qmdmmtranscript_p.cpp)
target_include_directories(tst_qmdmmnetworking_tst_qmdmmnetworking_cpp6 PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")
# The configuration cases read up to 0.16 s and take the floor.
add_qmdmmnetworking_test(tst_qmdmmserverconfiguration.cpp 60)
# The transcript unit lives in src/ and is private to the module: a default build does not export
# private symbols, so the suite compiles that source beside the case instead of linking against an
# export it would not have. QMdmmBot and QMdmmGui hold their own src/ sources the same way. The
# cases write into temporary directories and read them back, which takes the floor.
add_qmdmmnetworking_test(tst_qmdmmtranscript.cpp 60)
target_sources(tst_qmdmmnetworking_tst_qmdmmtranscript_cpp6 PRIVATE ../src/qmdmmtranscript_p.cpp)
target_include_directories(tst_qmdmmnetworking_tst_qmdmmtranscript_cpp6 PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../src")

if (Qt6_FOUND)
    add_executable(tst_qmdmm_smoke6 EXCLUDE_FROM_ALL tst_smoke_main.cpp)
    add_dependencies(QMdmmNetworking_Test tst_qmdmm_smoke6)
    target_link_libraries(tst_qmdmm_smoke6 PRIVATE QMdmm6::Core QMdmm6::Networking)

    set_target_properties(tst_qmdmm_smoke6 PROPERTIES AUTOMOC ON AUTOUIC ON AUTORCC ON)

    # Two cases cover the playerNumPerRoom boundary: the default (2, the minimum
    # valid room) and the high end (8), so a room-size regression at either end
    # of the supported 2..9 range is caught.
    add_test(NAME "QMdmmNetworking - Smoke - Qt6" COMMAND tst_qmdmm_smoke6)
    add_test(NAME "QMdmmNetworking - Smoke <8 players> - Qt6" COMMAND tst_qmdmm_smoke6 8)

    # Both smoke cases play a whole game, which is what the 20 s reading is: six times that
    # rounds up to 180 s. See the note in QMdmmCore/test/CMakeLists.txt.
    set_tests_properties(
        "QMdmmNetworking - Smoke - Qt6"
        "QMdmmNetworking - Smoke <8 players> - Qt6"
        PROPERTIES TIMEOUT 180
    )
endif()
