cmake_minimum_required(VERSION 3.5)

project(cpulimit LANGUAGES C)

# --- 1. Operating System Compatibility Check ---
set(CPULIMIT_SUPPORTED_OS Linux Darwin FreeBSD)
list(FIND CPULIMIT_SUPPORTED_OS ${CMAKE_SYSTEM_NAME} _cpulimit_os_index)
if(_cpulimit_os_index EQUAL -1)
    message(FATAL_ERROR
        "Unsupported operating system: ${CMAKE_SYSTEM_NAME}\n"
        "Supported: ${CPULIMIT_SUPPORTED_OS}"
    )
endif()

# --- 2. Include CMake Modules ---
include(GNUInstallDirs)
include(CTest)

# --- 3. Global C Language Standard Settings ---
set(CMAKE_C_STANDARD 90)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# --- 4. Default Build Type ---
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS
        Debug Release RelWithDebInfo MinSizeRel
    )
endif()

# --- 5. Project Options ---
option(CPULIMIT_BUILD_TESTS "Build test binaries" ON)
option(CPULIMIT_WERROR "Turn the project warnings into errors" OFF)

# --- 6. Build Utilities and Settings ---
include(cmake/CheckedFlags.cmake)
include(cmake/CpulimitOptions.cmake)

# --- 7. Subdirectories ---
add_subdirectory(src)
if(CPULIMIT_BUILD_TESTS)
    add_subdirectory(tests)
endif()

# --- 8. Tool Discovery ---
find_program(CLANG_FORMAT_EXECUTABLE clang-format)
find_program(CPPCHECK_EXECUTABLE cppcheck)
find_program(CLANG_TIDY_EXECUTABLE clang-tidy)
find_program(VALGRIND_EXECUTABLE valgrind)

# Decide whether valgrind can run before warning about a missing tool.
set(CPULIMIT_VALGRIND_SUPPORTED TRUE)
set(CPULIMIT_VALGRIND_SKIP_REASON "a cross-compiled test binary")
if(CMAKE_CROSSCOMPILING)
    set(CPULIMIT_VALGRIND_SUPPORTED FALSE)
endif()
string(TOUPPER "${CMAKE_BUILD_TYPE}" _cpulimit_build_type)
set(_cpulimit_static_flags
    "${CMAKE_C_FLAGS} ${CMAKE_C_FLAGS_${_cpulimit_build_type}} ${CMAKE_EXE_LINKER_FLAGS} ${CMAKE_EXE_LINKER_FLAGS_${_cpulimit_build_type}}")
if(_cpulimit_static_flags MATCHES "(^| )-static( |$)")
    set(CPULIMIT_VALGRIND_SUPPORTED FALSE)
    set(CPULIMIT_VALGRIND_SKIP_REASON "a statically linked test binary")
endif()
# Valgrind on macOS aborts inside its own signal handling while the suite
# installs handlers (m_signals.c assertion). Skip the target there instead of
# reporting a false product failure; Linux and FreeBSD still run memcheck.
if(APPLE)
    set(CPULIMIT_VALGRIND_SUPPORTED FALSE)
    set(CPULIMIT_VALGRIND_SKIP_REASON
        "macOS valgrind signal handling (upstream assertion)")
endif()

if(NOT CLANG_FORMAT_EXECUTABLE)
    message(WARNING
        "clang-format not found; 'format' target will fail at build time. "
        "Install clang-format to enable source formatting."
    )
endif()

if(NOT CPPCHECK_EXECUTABLE)
    message(WARNING
        "cppcheck not found; 'check' target will fail at build time. "
        "Install cppcheck to enable static analysis."
    )
endif()

if(NOT CLANG_TIDY_EXECUTABLE)
    message(WARNING
        "clang-tidy not found; 'check' target will fail at build time. "
        "Install clang-tidy to enable static analysis."
    )
endif()

if(CPULIMIT_BUILD_TESTS AND CPULIMIT_VALGRIND_SUPPORTED AND
   NOT VALGRIND_EXECUTABLE)
    message(WARNING
        "valgrind not found; 'valgrind' target will fail at build time. "
        "Install valgrind to enable dynamic analysis."
    )
endif()

# --- 9. Check Target (Static Analysis) ---
#
# Runs cppcheck and clang-tidy on src/ and, when tests are enabled,
# tests/, generating per-directory report files.
#
# Usage:
#   cmake --build <build-dir> --target check

add_custom_target(check
    COMMAND
        ${CMAKE_COMMAND}
        "-DCPPCHECK_EXECUTABLE=${CPPCHECK_EXECUTABLE}"
        "-DCLANG_TIDY_EXECUTABLE=${CLANG_TIDY_EXECUTABLE}"
        "-DSRC_DIR=${PROJECT_SOURCE_DIR}/src"
        "-DTESTS_DIR=${PROJECT_SOURCE_DIR}/tests"
        "-DBUILD_DIR=${CMAKE_BINARY_DIR}"
        "-DCMAKE_SYSTEM_NAME=${CMAKE_SYSTEM_NAME}"
        "-DBUILD_TESTS=${CPULIMIT_BUILD_TESTS}"
        -P "${PROJECT_SOURCE_DIR}/cmake/RunCheck.cmake"
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
    COMMENT "Running static analysis (cppcheck + clang-tidy)..."
    VERBATIM
)

# --- 10. Format Target ---
#
# Runs clang-format -i on all C source and header files in src/ and
# tests/.
#
# Usage:
#   cmake --build <build-dir> --target format

add_custom_target(format
    COMMAND
        ${CMAKE_COMMAND}
        "-DCLANG_FORMAT_EXECUTABLE=${CLANG_FORMAT_EXECUTABLE}"
        "-DSRC_DIR=${PROJECT_SOURCE_DIR}/src"
        "-DTESTS_DIR=${PROJECT_SOURCE_DIR}/tests"
        -P "${PROJECT_SOURCE_DIR}/cmake/RunFormat.cmake"
    WORKING_DIRECTORY "${PROJECT_SOURCE_DIR}"
    COMMENT "Formatting source files with clang-format..."
    VERBATIM
)

# --- 11. Valgrind Target (Dynamic Analysis) ---
#
# Runs the test binary under valgrind to detect memory errors and
# leaks.  Created when tests are enabled; fails at build time if
# valgrind is not installed.
#
# Valgrind interposes on the C library through the dynamic linker, so it
# cannot analyse a statically linked binary: the binary's own allocator
# stays invisible to it, every heap block reads as uninitialised, and
# --error-exitcode then turns the exit status of every forked child into
# a failure.  The cross builds (musl, uClibc, OpenWrt SDK) all link
# -static, so they get a target that reports the skip instead.
#
# Usage:
#   cmake --build <build-dir> --target valgrind

if(CPULIMIT_BUILD_TESTS)
    if(CPULIMIT_VALGRIND_SUPPORTED)
        add_custom_target(valgrind
            COMMAND
                ${CMAKE_COMMAND}
                "-DVALGRIND_EXECUTABLE=${VALGRIND_EXECUTABLE}"
                "-DTEST_BINARY=$<TARGET_FILE:cpulimit_test>"
                -P "${PROJECT_SOURCE_DIR}/cmake/RunValgrind.cmake"
            COMMENT "Running dynamic analysis with valgrind..."
            WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/tests"
            VERBATIM
        )
        add_dependencies(valgrind cpulimit_test busy multi_process_busy)
    else()
        add_custom_target(valgrind
            COMMAND
                ${CMAKE_COMMAND} -E echo
                "valgrind skipped: ${CPULIMIT_VALGRIND_SKIP_REASON} cannot be analysed"
            COMMENT "Skipping dynamic analysis (unsupported binary)..."
            VERBATIM
        )
    endif()
else()
    add_custom_target(valgrind
        COMMAND
            ${CMAKE_COMMAND} -E echo
            "valgrind skipped: tests are disabled"
        COMMENT "Skipping dynamic analysis (no test binary)..."
        VERBATIM
    )
endif()

# --- 12. Uninstall Target ---
#
# Removes all files recorded in the CMake install manifest.
#
# Usage:
#   sudo cmake --build <build-dir> --target uninstall

add_custom_target(uninstall
    COMMAND
        ${CMAKE_COMMAND}
        "-DBUILD_DIR=${CMAKE_BINARY_DIR}"
        -P "${PROJECT_SOURCE_DIR}/cmake/Uninstall.cmake"
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
    COMMENT "Uninstalling..."
    VERBATIM
)
