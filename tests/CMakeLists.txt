find_package(Threads REQUIRED)

# --- busy ---
add_executable(busy
    busy.c
    ${PROJECT_SOURCE_DIR}/src/cpu_count.c
    ${PROJECT_SOURCE_DIR}/src/file_io.c
    ${PROJECT_SOURCE_DIR}/src/signal_handler.c
    ${PROJECT_SOURCE_DIR}/src/util.c
)
target_link_libraries(busy ${CPULIMIT_PLATFORM_LIBS} Threads::Threads)
add_checked_flags(busy CPULIMIT_C_FLAGS)

# --- multi_process_busy ---
add_executable(multi_process_busy
    multi_process_busy.c
    ${PROJECT_SOURCE_DIR}/src/cpu_count.c
    ${PROJECT_SOURCE_DIR}/src/file_io.c
    ${PROJECT_SOURCE_DIR}/src/signal_handler.c
    ${PROJECT_SOURCE_DIR}/src/util.c
)
target_link_libraries(multi_process_busy ${CPULIMIT_PLATFORM_LIBS})
add_checked_flags(multi_process_busy CPULIMIT_C_FLAGS)

# --- 21. Deterministic timing seam (test binary only) ---
#
# The race tests in cpulimit_test.c must not depend on scheduling luck, so
# they replace the sources of non-determinism: the monotonic clock and the
# sleeps driven by it, the process iterator, the renamed libc/POSIX calls
# (signals, duty-cycle jitter and child reaping) and cpulimit_getloadavg().
#
# The replacements are reached by renaming those entry points at compile
# time, only for the sources compiled into this test binary; cpulimit_test.c
# itself is deliberately left alone so that it keeps calling the real
# implementations and can therefore forward to them while the seam is
# inactive. Linker interposition (-Wl,--wrap=...) is not used because
# Apple's ld64 rejects it ("ld: unknown options: --wrap=kill").
#
# A file that DEFINES a renamed function must be excluded from that one
# rename only, otherwise its definition would be renamed too and collide
# with the replacement. Excluding it from the whole set would silently
# leave that file on the real clock, iterator and sleeps:
#   - time_util.c defines get_current_time() and sleep_timespec()
#   - the platform iterators define init_process_iterator(),
#     get_next_process() and close_process_iterator()
#   - limit_process.c defines limit_process()
# so each seam group below gets every rename except its own.
#
# Signals, randomness and child reaping are libc/POSIX symbols that compile
# cleanly as C++ on every supported platform, so the test build renames them
# directly in the translation units that call them. The malloc rename also
# defines _GLIBCXX_INCLUDE_NEXT_C_HEADERS: libstdc++ then uses the C header
# directly instead of its "using ::malloc;" declaration, while other C++
# libraries ignore the macro. The load average is reached through
# cpulimit_getloadavg(), the project's own wrapper around BSD/GNU getloadavg(),
# so it is renamed as a group of its own: renaming the libc name would instead
# fight the fallback that provides it on uClibc < 1.0.42.

set(CPULIMIT_TEST_SEAM_ALL
    kill=cpulimit_test_kill
    random=cpulimit_test_random
    waitpid=cpulimit_test_waitpid)

set(CPULIMIT_TEST_SEAM_LOADAVG
    cpulimit_getloadavg=cpulimit_test_getloadavg)

set(CPULIMIT_TEST_SEAM_MALLOC
    malloc=cpulimit_test_malloc
    _GLIBCXX_INCLUDE_NEXT_C_HEADERS=1)

set(CPULIMIT_TEST_SEAM_TIME_ITER
    get_current_time=cpulimit_test_get_current_time
    sleep_timespec=cpulimit_test_sleep_timespec
    init_process_iterator=cpulimit_test_init_process_iterator
    get_next_process=cpulimit_test_get_next_process
    close_process_iterator=cpulimit_test_close_process_iterator)

set(CPULIMIT_TEST_SEAM_LIMIT
    limit_process=cpulimit_test_limit_process)

set(CPULIMIT_TEST_SEAM_UPDATE
    update_process_set=cpulimit_test_update_process_set)

set(CPULIMIT_TEST_SEAM_STARTTIME
    get_process_start_time=cpulimit_test_get_process_start_time)

# Only the macOS backend calls sysctl(), so the rename is scoped to that
# source and lets a test inject per-process argv[0] read failures.
if(APPLE)
    set_source_files_properties(
        ${PROJECT_SOURCE_DIR}/src/process_iterator_apple.c
        PROPERTIES COMPILE_DEFINITIONS "sysctl=cpulimit_test_sysctl")
endif()

set(CPULIMIT_TEST_SEAM_TIME_ITER_DEFINERS
    ${PROJECT_SOURCE_DIR}/src/time_util.c
    ${PROJECT_SOURCE_DIR}/src/process_iterator_linux.c
    ${PROJECT_SOURCE_DIR}/src/process_iterator_freebsd.c
    ${PROJECT_SOURCE_DIR}/src/process_iterator_apple.c)

set(CPULIMIT_TEST_SEAM_LIMIT_DEFINERS
    ${PROJECT_SOURCE_DIR}/src/limit_process.c)

set(CPULIMIT_TEST_SEAM_UPDATE_DEFINERS
    ${PROJECT_SOURCE_DIR}/src/process_set.c
    ${PROJECT_SOURCE_DIR}/src/stopped_pids.c)

# get_process_start_time() is defined in process_iterator_common.c, so that
# file keeps the real implementation; every other translation unit that calls
# it (limiter.c and process_set.c) gets the seam.
# The seam reads start times from a dedicated queue, decoupled from the process
# iterator seam, so the extra bookkeeping read V1 added in -e mode does not shift
# the scan-frame accounting of unrelated iterator-driven tests.
set(CPULIMIT_TEST_SEAM_STARTTIME_DEFINERS
    ${PROJECT_SOURCE_DIR}/src/process_iterator_common.c)

# util.c defines cpulimit_getloadavg(), so it keeps its real name.
set(CPULIMIT_TEST_SEAM_LOADAVG_DEFINERS
    ${PROJECT_SOURCE_DIR}/src/util.c)

# child_exec.c is the malloc group's source. util.c also receives the malloc
# rename through LOADAVG_DEFINITIONS, because it defines cpulimit_getloadavg()
# and cannot join this group without losing that rename exception.
set(CPULIMIT_TEST_SEAM_MALLOC_DEFINERS
    ${PROJECT_SOURCE_DIR}/src/child_exec.c)

# The groups have to be disjoint: each source belongs to exactly one object
# library so the seam definitions stay private to cpulimit_test. Directory
# source properties would leak them to busy and multi_process_busy.
set(CPULIMIT_TEST_SEAM_PLAIN_SOURCES ${CPULIMIT_SRC_COMMON})
list(REMOVE_ITEM CPULIMIT_TEST_SEAM_PLAIN_SOURCES
     ${CPULIMIT_TEST_SEAM_TIME_ITER_DEFINERS}
     ${CPULIMIT_TEST_SEAM_LIMIT_DEFINERS}
     ${CPULIMIT_TEST_SEAM_UPDATE_DEFINERS}
     ${CPULIMIT_TEST_SEAM_STARTTIME_DEFINERS}
     ${CPULIMIT_TEST_SEAM_LOADAVG_DEFINERS}
     ${CPULIMIT_TEST_SEAM_MALLOC_DEFINERS})

set(CPULIMIT_TEST_SEAM_TIME_ITER_SOURCES
    ${CPULIMIT_TEST_SEAM_TIME_ITER_DEFINERS})
set(CPULIMIT_TEST_SEAM_LIMIT_SOURCES ${CPULIMIT_TEST_SEAM_LIMIT_DEFINERS})
set(CPULIMIT_TEST_SEAM_UPDATE_SOURCES ${CPULIMIT_TEST_SEAM_UPDATE_DEFINERS})
set(CPULIMIT_TEST_SEAM_STARTTIME_SOURCES
    ${CPULIMIT_TEST_SEAM_STARTTIME_DEFINERS})
set(CPULIMIT_TEST_SEAM_LOADAVG_SOURCES ${CPULIMIT_TEST_SEAM_LOADAVG_DEFINERS})
set(CPULIMIT_TEST_SEAM_MALLOC_SOURCES ${CPULIMIT_TEST_SEAM_MALLOC_DEFINERS})

set(CPULIMIT_TEST_SEAM_PLAIN_DEFINITIONS
    ${CPULIMIT_TEST_SEAM_ALL}
    ${CPULIMIT_TEST_SEAM_LOADAVG}
    ${CPULIMIT_TEST_SEAM_TIME_ITER}
    ${CPULIMIT_TEST_SEAM_LIMIT}
    ${CPULIMIT_TEST_SEAM_UPDATE}
    ${CPULIMIT_TEST_SEAM_STARTTIME})
set(CPULIMIT_TEST_SEAM_MALLOC_DEFINITIONS
    ${CPULIMIT_TEST_SEAM_ALL}
    ${CPULIMIT_TEST_SEAM_LOADAVG}
    ${CPULIMIT_TEST_SEAM_TIME_ITER}
    ${CPULIMIT_TEST_SEAM_LIMIT}
    ${CPULIMIT_TEST_SEAM_UPDATE}
    ${CPULIMIT_TEST_SEAM_STARTTIME}
    ${CPULIMIT_TEST_SEAM_MALLOC})
set(CPULIMIT_TEST_SEAM_TIME_ITER_DEFINITIONS
    ${CPULIMIT_TEST_SEAM_ALL}
    ${CPULIMIT_TEST_SEAM_LOADAVG}
    ${CPULIMIT_TEST_SEAM_LIMIT}
    ${CPULIMIT_TEST_SEAM_UPDATE}
    ${CPULIMIT_TEST_SEAM_STARTTIME})
set(CPULIMIT_TEST_SEAM_LIMIT_DEFINITIONS
    ${CPULIMIT_TEST_SEAM_ALL}
    ${CPULIMIT_TEST_SEAM_LOADAVG}
    ${CPULIMIT_TEST_SEAM_TIME_ITER}
    ${CPULIMIT_TEST_SEAM_UPDATE}
    ${CPULIMIT_TEST_SEAM_STARTTIME})
# process_set.c and stopped_pids.c additionally get add_list_elem() renamed, so
# a test can starve one list element without guessing which call it is: the
# switch below fails the very next one. add_list_elem() is a project symbol no
# system header names, so the rename compiles as C and as C++ alike. Only these
# files get it, so every other allocation stays real.
set(CPULIMIT_TEST_SEAM_UPDATE_DEFINITIONS
    ${CPULIMIT_TEST_SEAM_ALL}
    ${CPULIMIT_TEST_SEAM_LOADAVG}
    ${CPULIMIT_TEST_SEAM_TIME_ITER}
    ${CPULIMIT_TEST_SEAM_LIMIT}
    ${CPULIMIT_TEST_SEAM_STARTTIME}
    add_list_elem=cpulimit_test_add_list_elem)
set(CPULIMIT_TEST_SEAM_STARTTIME_DEFINITIONS
    ${CPULIMIT_TEST_SEAM_ALL}
    ${CPULIMIT_TEST_SEAM_LOADAVG}
    ${CPULIMIT_TEST_SEAM_TIME_ITER}
    ${CPULIMIT_TEST_SEAM_LIMIT}
    ${CPULIMIT_TEST_SEAM_UPDATE})
set(CPULIMIT_TEST_SEAM_LOADAVG_DEFINITIONS
    ${CPULIMIT_TEST_SEAM_ALL}
    ${CPULIMIT_TEST_SEAM_TIME_ITER}
    ${CPULIMIT_TEST_SEAM_LIMIT}
    ${CPULIMIT_TEST_SEAM_UPDATE}
    ${CPULIMIT_TEST_SEAM_STARTTIME}
    ${CPULIMIT_TEST_SEAM_MALLOC})

foreach(_seam_group IN ITEMS PLAIN TIME_ITER LIMIT UPDATE STARTTIME LOADAVG MALLOC)
    string(TOLOWER "${_seam_group}" _seam_group_lower)
    add_library(cpulimit_test_${_seam_group_lower} OBJECT
        ${CPULIMIT_TEST_SEAM_${_seam_group}_SOURCES})
    target_include_directories(cpulimit_test_${_seam_group_lower} PRIVATE
        ${PROJECT_SOURCE_DIR}/src)
    target_compile_definitions(cpulimit_test_${_seam_group_lower} PRIVATE
        ${CPULIMIT_TEST_SEAM_${_seam_group}_DEFINITIONS})
    add_checked_flags(cpulimit_test_${_seam_group_lower} CPULIMIT_C_FLAGS)
endforeach()

add_executable(cpulimit_test
    cpulimit_test.c
    $<TARGET_OBJECTS:cpulimit_test_plain>
    $<TARGET_OBJECTS:cpulimit_test_time_iter>
    $<TARGET_OBJECTS:cpulimit_test_limit>
    $<TARGET_OBJECTS:cpulimit_test_update>
    $<TARGET_OBJECTS:cpulimit_test_starttime>
    $<TARGET_OBJECTS:cpulimit_test_loadavg>
    $<TARGET_OBJECTS:cpulimit_test_malloc>
)
target_include_directories(cpulimit_test PRIVATE ${PROJECT_SOURCE_DIR}/src)
target_link_libraries(cpulimit_test ${CPULIMIT_PLATFORM_LIBS})
add_checked_flags(cpulimit_test CPULIMIT_C_FLAGS)

add_test(NAME cpulimit_unit_tests COMMAND cpulimit_test)
set_tests_properties(cpulimit_unit_tests PROPERTIES TIMEOUT 120)
