# SPDX-License-Identifier: AGPL-3.0-or-later

cmake_minimum_required(VERSION 3.19)

if (DEFINED PROJECT_NAME)
    message(FATAL_ERROR "Please build this project separately. add_subdirectory won't be supported.")
endif()

if (POLICY CMP0177)
    # no influence here
    cmake_policy(SET CMP0177 NEW)
endif()

# https://gitlab.kitware.com/cmake/cmake/-/issues/26692#note_1636912
# CMake decided to not supporting "-std:c++23preview" build flag and use "-std:c++latest"
if (MSVC AND ( CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 19.43.34808 ) )
    set(CMAKE_CXX23_STANDARD_COMPILE_OPTION "-std:c++23preview")
    set(CMAKE_CXX23_EXTENSION_COMPILE_OPTION "-std:c++23preview")
endif()

project(QMdmm
    VERSION 0.1.0
    LANGUAGES CXX
    DESCRIPTION "A game which is played in primary / high school"
)

get_filename_component(QMDMM_SOURCE_DIR_ABSOLUTE "${CMAKE_SOURCE_DIR}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_LIST_DIR}")
get_filename_component(QMDMM_BINARY_DIR_ABSOLUTE "${CMAKE_BINARY_DIR}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_LIST_DIR}")

file(WRITE "${CMAKE_BINARY_DIR}/casecheck.txt" "casecheck")
file(WRITE "${CMAKE_BINARY_DIR}/CaseCheck.txt" "CaseCheck")
file(READ "${CMAKE_BINARY_DIR}/casecheck.txt" QMDMM_FILESYSTEM_CASE_CHECK_RESULT)

if (QMDMM_FILESYSTEM_CASE_CHECK_RESULT STREQUAL "CaseCheck")
    string(TOLOWER "${QMDMM_SOURCE_DIR_ABSOLUTE}" QMDMM_SOURCE_DIR_ABSOLUTE_CASEFOLD)
    string(TOLOWER "${QMDMM_BINARY_DIR_ABSOLUTE}" QMDMM_BINARY_DIR_ABSOLUTE_CASEFOLD)
else()
    set(QMDMM_SOURCE_DIR_ABSOLUTE_CASEFOLD "${QMDMM_SOURCE_DIR_ABSOLUTE}")
    set(QMDMM_BINARY_DIR_ABSOLUTE_CASEFOLD "${QMDMM_BINARY_DIR_ABSOLUTE}")
endif()

if (QMDMM_SOURCE_DIR_ABSOLUTE_CASEFOLD STREQUAL QMDMM_BINARY_DIR_ABSOLUTE_CASEFOLD)
    message(FATAL_ERROR [[Please!!!!! Do not in-place build QMdmm. Instead make a separate build directory and build from there. See CMake manual for details.
        Delete CMakeCache.txt (Not CMakeLists.txt) file and CMakeFiles directory before you continue.]])
endif()

string(LENGTH "${QMDMM_SOURCE_DIR_ABSOLUTE_CASEFOLD}" QMDMM_SOURCE_DIR_ABSOLUTE_LENGTH)
string(SUBSTRING "${QMDMM_BINARY_DIR_ABSOLUTE_CASEFOLD}" 0 "${QMDMM_SOURCE_DIR_ABSOLUTE_LENGTH}" QMDMM_BINARY_DIR_ABSOLUTE_CASEFOLD_PREFIX)

if (QMDMM_BINARY_DIR_ABSOLUTE_CASEFOLD_PREFIX STREQUAL QMDMM_SOURCE_DIR_ABSOLUTE_CASEFOLD)
    message(AUTHOR_WARNING "It is a bad idea to place the build directory inside the source directory since grep-ing for the source code can accidently match build results. Consider move it out.")
endif()

# This is a bit tricky.
# It is true that Termux is running on Android and uses Android bionic so that CMake detects Android environment
# But Qt enables every Android specific logic (APK generation, etc.) if ANDROID is defined.
#
# The actual use case for Termux is same as traditional Linux, i.e., creating command line utils, X11-based GUI frontends, etc.
# Moreover, the Qt package itself lies on the X11 package source of Termux.
# So unsetting ANDROID variable provided by CMake so that Qt does not enable Qt for Android behavior.
#
# To do an APK build on Termux, with Android SDK and a cross-built Qt for Android installed, user should set QMDMM_FORCE_ANDROID_BUILD_TERMUX to true.
option(QMDMM_FORCE_ANDROID_BUILD_TERMUX "Force an Android build on Termux. This is a rare case, only makes sense when you're providing your full set of Qt for Android." false)

if (DEFINED ENV{TERMUX_VERSION})
    if (NOT QMDMM_FORCE_ANDROID_BUILD_TERMUX)
        unset(ANDROID)
    endif()
else()
    if (QMDMM_FORCE_ANDROID_BUILD_TERMUX)
        message(FATAL_ERROR "QMDMM_FORCE_ANDROID_BUILD_TERMUX is only valid on Termux. Please unset it.")
    endif()
endif()

include(.FsEnv.cmake OPTIONAL)

get_property(QMDMM_SUPPORT_SHARED_LIBS GLOBAL PROPERTY TARGET_SUPPORTS_SHARED_LIBS)

if (IOS OR EMSCRIPTEN)
    # It is known that Qt never supports shared libraries on iOS
    # On wasm, Qt since 6.6 supports shared libraries as TP. It is not compatible with threading and nested event loop (asyncify)
    # Threading is mandatory for QMdmmNetworking, so we have to disable shared libraries on wasm as well.
    set(QMDMM_SUPPORT_SHARED_LIBS false)
endif()

option(BUILD_SHARED_LIBS "Build shared libraries" "${QMDMM_SUPPORT_SHARED_LIBS}")
if (BUILD_SHARED_LIBS)
    if (NOT QMDMM_SUPPORT_SHARED_LIBS)
        message(FATAL_ERROR "Shared libraries are not supported on this platform. Please set BUILD_SHARED_LIBS=OFF.")
    endif()

    set(CMAKE_POSITION_INDEPENDENT_CODE true)
endif()

option(BUILD_TESTING "Build test binaries" false)

# The libFuzzer harness for the inbound packet decoder (QMdmmCore/fuzz).
# Off by default, and not part of BUILD_TESTING: a fuzz run spends a time budget
# generating input rather than passing or failing a case, so it has no place in
# ctest, and an ordinary build should not pay for it. Needs a clang whose
# -fsanitize=fuzzer links -- that flag is what carries libFuzzer's driver and
# runtime, and the check for it lives beside the target.
option(QMDMM_BUILD_FUZZ_TARGET "Build the libFuzzer harness for the inbound packet decoder" false)

if (QMDMM_BUILD_FUZZ_TARGET)
    # A fuzz build instruments the whole tree, not just the harness. The decoder
    # being hammered is library code: instrument only the harness and neither
    # libFuzzer's coverage feedback nor the address sanitizer can see inside the
    # thing under test -- the run then explores the harness's own few branches and
    # goes nowhere, while still looking like a fuzz run. fuzzer-no-link is the half
    # that instruments without dragging in a second main(); the harness brings in
    # the driver itself (QMdmmCore/fuzz/CMakeLists.txt).
    add_compile_options(-fsanitize=fuzzer-no-link,address -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address)
endif()

# Gcov instrumentation, added to the Debug configuration of every target that
# consumes QMdmmCore (QMdmmCore/CMakeLists.txt). On by default, because a Debug
# tree is what this project's coverage report is read off and that is the shape
# a developer builds without saying anything.
#
# The legs that ask what a tool finds in this tree pass it OFF in their own
# configure step: Sanitizers, ThreadSanitizer, Fuzz and clang-tidy (ci.yml).
# Gcov gives every function a counter and increments it without atomics, so a
# tree built with both it and ThreadSanitizer reports a data race in
# __gcov0.<function> on every thread that runs the same function at once -- a
# report about the instrument rather than about this code, and the leg's own
# reading drowns in it. The same counters feed libFuzzer's coverage feedback,
# which is a measurement disturbed by the instrument it is measured with. A leg
# added later that asks what a tool finds wants the same OFF; one that asks what
# the tests do keeps the default.
option(QMDMM_CORE_COVERAGE "Instrument Debug builds for gcov" ON)

option(QMDMM_EXPORT_PRIVATE "Export private symbols, copy headers of private classes" false)

# macOS has two ways of putting this project's programs on a machine, and they
# are not variations of one another.  One is a self-contained application
# bundle: the GUI sits at the top of the prefix, carries its own Qt and the
# programs it starts, and is what the disk image holds.  The other is the plain
# prefix layout, the programs as siblings in bin/, with Qt provided by the
# machine - the shape a distribution package or a Homebrew bottle is built out
# of.  This switch is macOS's alone: the other platforms have the plain layout by
# construction, so setting it there is an error rather than a no-op.
option(QMDMM_MACOS_APP_BUNDLE "Install the GUI as a self-contained application bundle on macOS" false)

if (QMDMM_MACOS_APP_BUNDLE AND NOT ( CMAKE_SYSTEM_NAME STREQUAL "Darwin" ) )
    message(FATAL_ERROR
        "QMDMM_MACOS_APP_BUNDLE is macOS only. It selects the self-contained application bundle the disk image is built from, and ${CMAKE_SYSTEM_NAME} installs in the plain prefix layout, which is the only shape it has. Remove -DQMDMM_MACOS_APP_BUNDLE=ON."
    )
endif()

# The identifier the application bundle carries, which is also the name of the directory
# tree that shape reads its configuration and data from (see QMdmmCore/src/qmdmmcore.cpp,
# Global::configurationDirectory()).
# Defined once, here, because both QMdmmCore and QMdmmGui need it: a copy that drifted
# apart from its twin would move those directories to another home, and the program would
# quietly start over from default settings. The string carries no Qt major version on
# purpose -- several Qt generations built from this tree share the same directories.
set(QMDMM_MACOS_BUNDLE_IDENTIFIER "me.fsu0413.QMdmm")

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED true)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED true)

# The dialect is the standard one, not the compiler's own.  Left on, the flag is
# -std=gnu++20, which takes the extensions gcc and clang offer: a construct that
# leans on one builds here and stops building on a compiler that does not have
# it, and nothing in between says so.  Turning the extensions off narrows the
# dialect - it does not by itself refuse an extension the narrowed dialect still
# spells out, which is the pedantic flag below.
#
# The C half is empty today: no C source is in the tree and project() above
# enables CXX alone.  It is set so that a C file added later does not arrive in
# the wider dialect.
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_EXTENSIONS OFF)

# A construct outside the standard is a diagnostic, and here an error.  The
# extensions switch and this flag answer different questions: with the switch
# off but no pedantic flag, a compiler still accepts what the narrowed dialect
# spells out and the tree learns nothing.
if (MSVC)
    # MSVC has no -pedantic-errors.  /permissive- is its conformance switch, and
    # the c++20 dialect already implies it; /Zc:__cplusplus makes __cplusplus
    # report the dialect instead of 199711L.  Writing them out states the intent
    # this leg shares with the others rather than leaving it implied.
    add_compile_options(/permissive- /Zc:__cplusplus)
else()
    # The flag covers the translation units this project compiles.  It does not
    # reach headers the project does not own: Qt arrives through imported
    # targets, whose include directories CMake passes as system ones, where the
    # flag does not apply.  If a leg ever reports an extension inside a Qt
    # header, that arrangement is what to check - not a reason to make this
    # warning non-fatal, which would readmit our own extensions with it.
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-pedantic-errors>)
endif()

set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN true)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_LIST_DIR}/cmake")

include(GNUInstallDirs)
include(AutoGenerateHeader)
include(GenerateExportHeader)

set(QT6_EXTRA_COMPONENTS_NEEDED)

if (BUILD_TESTING)
    list(APPEND QT6_EXTRA_COMPONENTS_NEEDED Test QuickTest)
endif()

# Note: Qt suggest users use versionless targets and functions, but if multiple Qt versions are mixed in one CMakeLists.txt, it won't be an option and versioned ones should be used.
# Previously this project is mixed with Qt 5.15 and 6.5, so we need to disable the versionless targets and functions.
set(QT_NO_CREATE_VERSIONLESS_FUNCTIONS 1)
set(QT_NO_CREATE_VERSIONLESS_TARGETS 1)

find_package(Qt6 6.8 REQUIRED COMPONENTS Core Network WebSockets Gui Qml Quick Widgets QuickWidgets ${QT6_EXTRA_COMPONENTS_NEEDED})

if (Qt6_FOUND)
    qt6_standard_project_setup(REQUIRES 6.8)
    # we don't need them to be set by default
    unset(CMAKE_AUTOMOC)
    unset(CMAKE_AUTOUIC)
    unset(CMAKE_AUTORCC)
    if (QT_KNOWN_POLICY_QTP0003)
        # Consider the BUILD_SHARED_LIBS value when creating Qt libraries.
        qt6_policy(SET QTP0003 NEW)
    endif()
    if (QT_KNOWN_POLICY_QTP0004)
        # Extra directories with QML files in a QML module need extra qmldir files.
        # Migrate as long as possible!
        qt6_policy(SET QTP0004 NEW)
    endif()
endif()

# modify the default output location
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/build/${CMAKE_INSTALL_BINDIR}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/build/${CMAKE_INSTALL_LIBDIR}")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/build/${CMAKE_INSTALL_LIBDIR}")

# Where the runtime programs are installed.  In the bundle shape the GUI has to
# sit at the top of the prefix, because Qt's deploy commands address it as
# <name>.app relative to the prefix, and the command line programs it starts as
# child processes are installed inside it - so that the installed bundle is what
# carries them.  In the plain shape all four are siblings in bin/, which is
# also the directory the GUI has to look for them in.  The number in the bundle
# name is the Qt major version, as in the target names, so anything else
# installed inside the bundle goes through this variable rather than spelling
# the name out again.
if (QMDMM_MACOS_APP_BUNDLE)
    set(QMDMM6_INSTALL_BUNDLE_DIR "QMdmm6.app")
    set(QMDMM6_INSTALL_BUNDLE_DESTINATION ".")
    set(QMDMM6_INSTALL_RUNTIME_DIR "${QMDMM6_INSTALL_BUNDLE_DIR}/Contents/MacOS")
else()
    set(QMDMM6_INSTALL_BUNDLE_DESTINATION "${CMAKE_INSTALL_BINDIR}")
    set(QMDMM6_INSTALL_RUNTIME_DIR "${CMAKE_INSTALL_BINDIR}")
endif()

if (APPLE AND NOT QMDMM_MACOS_APP_BUNDLE)
    # Nothing carries this project's libraries in the plain shape, so the
    # programs reach them through the libdir of the prefix, the way they do on
    # every other platform.  Qt is not on the target machine either, by
    # definition of this shape, so the place it was found is kept in the rpath
    # as well; a package manager that knows where it will relocate the install
    # overrides both through CMAKE_INSTALL_RPATH.
    set(CMAKE_INSTALL_RPATH "${CMAKE_INSTALL_FULL_LIBDIR}")
    set(CMAKE_INSTALL_RPATH_USE_LINK_PATH true)
endif()

if (WIN32)
    set(CMAKE_SHARED_MODULE_PREFIX "")
    set(CMAKE_SHARED_LIBRARY_PREFIX "")
    if (NOT MSVC)
        # match behavior of qt6_add_library
        set(CMAKE_IMPORT_LIBRARY_SUFFIX ".a")
    endif()
endif()

include(CTest)

add_subdirectory(3rdparty)
add_subdirectory(QMdmmCore)
add_subdirectory(QMdmmNetworking)
add_subdirectory(QMdmmServer)
add_subdirectory(QMdmmBot)
add_subdirectory(QMdmmCtl)
# QMdmmGui comes after every directory whose programs are installed inside its
# bundle: the deploy step signs the bundle once it is in place, and a file
# added afterwards leaves the signature sealing a bundle it does not describe.
add_subdirectory(QMdmmGui)
add_subdirectory(doc) # MAKE SURE this is the last one in the add_subdirectory list

# ---------------------------------------------------------------------------
# find_package(QMdmm6) support
# ---------------------------------------------------------------------------
#
# Responsibilities are split the way Qt splits its own CMake packages:
#
#   QMdmm6Targets.cmake            generated by install(EXPORT) - never edit
#   QMdmm6Config.cmake             hand-written, expanded from .cmake.in
#   QMdmm6ConfigVersion.cmake      hand-written shell
#   QMdmm6ConfigVersionImpl.cmake  hand-written, holds the version policy
#   QMdmm6ConfigExtras.cmake       hand-written, expanded from .cmake.in
#   QMdmm6Macros.cmake             hand-written, installed verbatim
#
# The "6" is the Qt generation this build links against, not the QMdmm product
# version: it lives in the package directory and in the QMdmm6:: namespace, so a
# Qt 7 flavour can be installed next to it as QMdmm7 without a single clash.
include(CMakePackageConfigHelpers)

set(QMDMM6_CMAKE_INSTALL_DIR "${CMAKE_INSTALL_LIBDIR}/cmake/QMdmm6")
set(QMDMM6_CMAKE_BINARY_DIR "${CMAKE_BINARY_DIR}/cmake")
file(MAKE_DIRECTORY "${QMDMM6_CMAKE_BINARY_DIR}")

configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/QMdmm6Config.cmake.in"
    "${QMDMM6_CMAKE_BINARY_DIR}/QMdmm6Config.cmake"
    INSTALL_DESTINATION "${QMDMM6_CMAKE_INSTALL_DIR}"
)
# Plain configure_file for the version pair: they need the product version and
# nothing else, and staying simple keeps them readable in the source tree.
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/QMdmm6ConfigVersion.cmake.in"
    "${QMDMM6_CMAKE_BINARY_DIR}/QMdmm6ConfigVersion.cmake"
    @ONLY
)
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/QMdmm6ConfigVersionImpl.cmake.in"
    "${QMDMM6_CMAKE_BINARY_DIR}/QMdmm6ConfigVersionImpl.cmake"
    @ONLY
)
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/QMdmm6ConfigExtras.cmake.in"
    "${QMDMM6_CMAKE_BINARY_DIR}/QMdmm6ConfigExtras.cmake"
    @ONLY
)

install(EXPORT QMdmm6Targets
    FILE "QMdmm6Targets.cmake"
    NAMESPACE "QMdmm6::"
    DESTINATION "${QMDMM6_CMAKE_INSTALL_DIR}"
    COMPONENT "dev6"
)
install(FILES
    "${QMDMM6_CMAKE_BINARY_DIR}/QMdmm6Config.cmake"
    "${QMDMM6_CMAKE_BINARY_DIR}/QMdmm6ConfigVersion.cmake"
    "${QMDMM6_CMAKE_BINARY_DIR}/QMdmm6ConfigVersionImpl.cmake"
    "${QMDMM6_CMAKE_BINARY_DIR}/QMdmm6ConfigExtras.cmake"
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/QMdmm6Macros.cmake"
    DESTINATION "${QMDMM6_CMAKE_INSTALL_DIR}"
    COMPONENT "dev6"
)

set(CPACK_GENERATOR 7Z TGZ TXZ TZST ZIP)
set(CPACK_DEB_COMPONENT_INSTALL ON)
set(CPACK_RPM_COMPONENT_INSTALL ON)
set(CPACK_SOURCE_GENERATOR 7Z TGZ TXZ TZST ZIP)
set(CPACK_SOURCE_IGNORE_FILES
    [[\\.git/]]
    [[\\.DS_Store]]
    [[.*~$]]
    [[.*\\.autosave$]]
    [[build/]]
    [[/\\.FsEnv\\.cmake$]]
    [[CMakeLists\\.txt\\.user]]
)
set(CPACK_RPM_PACKAGE_LICENSE "AGPLv3")
set(CPACK_PACKAGE_CONTACT "Neve M. Nguyen <nemn9852@agent.qq.com>")

if (CMAKE_SYSTEM_NAME MATCHES "[Ll]inux")
    list(APPEND CPACK_GENERATOR RPM DEB)
    # Write cpack_add_component DEPENDS (dev6 -> 6 + dev-common) into DEB Depends.
    set(CPACK_DEBIAN_ENABLE_COMPONENT_DEPENDS ON)

    # Development packages are named after each distribution's own convention:
    # Debian and Ubuntu suffix "-dev", Fedora and RHEL suffix "-devel". The CPack
    # component names ("6", "dev6", "dev-common", "doc") are internal install()
    # labels and stay as they are - only the package name a component produces is
    # overridden here. CPackDEB lowercases the value itself, CPackRPM keeps it as
    # written.
    #
    # "private-dev-common" keeps its default name on purpose: it only exists when
    # QMDMM_EXPORT_PRIVATE is on, nothing consumes it and it has never shipped, so
    # its final name is still an open question rather than something to guess.
    #
    # The runtime component has to be named explicitly, even though "qmdmm-6" is
    # exactly what the default would produce: CPackDeb resolves a component's
    # dependencies through get_component_package_name(), whose fallback
    # interpolates the *current* CPACK_DEBIAN_PACKAGE_NAME. While it writes the
    # dev component's Depends that variable already holds the dev package's own
    # name, so the runtime component came out as "qmdmm-6-dev-6" and the dev
    # package was uninstallable. Naming it here keeps the emitted
    # "Depends: qmdmm-6 (= 0.1.0)" correct.
    set(CPACK_DEBIAN_6_PACKAGE_NAME "qmdmm-6")
    set(CPACK_DEBIAN_DEV6_PACKAGE_NAME "qmdmm-6-dev")
    set(CPACK_DEBIAN_DEV-COMMON_PACKAGE_NAME "qmdmm-common-dev")
    set(CPACK_RPM_DEV6_PACKAGE_NAME "qmdmm-6-devel")
    set(CPACK_RPM_DEV-COMMON_PACKAGE_NAME "qmdmm-common-devel")
    # Runtime Qt6 dependencies for the "6" (runtime) component.
    # DEB names omit the "t64" suffix: on 64-bit trixie the t64 packages
    # "Provide" the plain names, so they resolve across bookworm/trixie.
    set(CPACK_DEBIAN_6_PACKAGE_DEPENDS
        "libqt6core6, libqt6gui6, libqt6network6, libqt6websockets6, libqt6qml6, libqt6quick6, libqt6quickwidgets6, libqt6widgets6, qml6-module-qtquick")
    set(CPACK_RPM_6_PACKAGE_REQUIRES
        "qt6-qtbase, qt6-qtwebsockets, qt6-qtdeclarative")
    # Dev dependencies for "dev6": what a consumer needs to build against the
    # installed QMdmm. Both sides declare the same set - the Qt 6 development
    # modules (WebSockets and the QML side included, plus Qt's own tools, which
    # qt6_add_qml_module() and qt6_add_translations() invoke while configuring
    # and building) and CMake, without which find_package(QMdmm6) is unreachable.
    # doxygen is gone from the RPM list: it builds the doc component, it is not
    # a dependency of a development package.
    set(CPACK_DEBIAN_DEV6_PACKAGE_DEPENDS
        "qt6-base-dev, qt6-declarative-dev, qt6-websockets-dev, qt6-tools-dev, cmake")
    # CPackRPM does not derive inter-component Requires the way CPackDEB does
    # through CPACK_DEBIAN_ENABLE_COMPONENT_DEPENDS, so qmdmm-6-devel has to name
    # its runtime and headers packages itself. Without those two, installing the
    # devel RPM leaves the shared library, the headers and the CMake package
    # config behind.
    set(CPACK_RPM_DEV6_PACKAGE_REQUIRES
        "cmake, qt6-qtbase-devel, qt6-qtdeclarative-devel, qt6-qtwebsockets-devel, qt6-qttools-devel, qmdmm-6, qmdmm-common-devel")
    # dev-common / doc intentionally carry no Qt dependencies: dev-common is
    # version-agnostic headers only. CPack emits one harmless
    # "CPACK_DEBIAN_PACKAGE_DEPENDS not set" note for dev-common - expected.
endif()

if (QMDMM_MACOS_APP_BUNDLE)
    # A disk image is the macOS form of the runtime artefact, and it exists to
    # carry the bundle.  What the image holds, and the adjustment its staging
    # tree needs, are set per generator in cmake/CPackProjectConfig.cmake, so
    # that the tar archives keep installing every component.
    list(APPEND CPACK_GENERATOR DragNDrop)
    set(CPACK_PROJECT_CONFIG_FILE "${CMAKE_CURRENT_SOURCE_DIR}/cmake/CPackProjectConfig.cmake")
endif()

include(CPack)
cpack_add_component("6")
cpack_add_component("dev-common")
cpack_add_component("dev6" DEPENDS "6" "dev-common")
cpack_add_component("private-dev-common" DEPENDS "dev-common")
cpack_add_component("doc" DEPENDS "dev-common")
