include ../common.mk

# Target binaries and source directory
TARGETS := $(patsubst %.c,%,$(wildcard *.c))
SRC := ../src
# Every object here compiles code that includes headers from src/, so a
# header change has to invalidate it. src/Makefile already lists all of its
# headers as prerequisites for the same reason; without this, "make test"
# after editing a src/ header links a stale test binary while the main
# cpulimit binary is rebuilt from the new declarations.
TEST_HEADER_DEPS := $(wildcard $(SRC)/*.h)

# The test binary is multi-threaded
PROJECT_CFLAGS += -pthread
PROJECT_LDFLAGS += -pthread

# Phony targets
.PHONY: all clean format check

# Default target
all: $(TARGETS)

# The load helpers need a subset of src/: the CPU count, the whole-file
# read it uses on Linux, signal handling and the generic helpers.
LOAD_HELPER_SRC := \
	$(wildcard $(SRC)/util.*) \
	$(wildcard $(SRC)/signal_handler.*) \
	$(wildcard $(SRC)/cpu_count.*) \
	$(wildcard $(SRC)/file_io.*)

# Objects for the shared subset. They are prefixed with load_ because the
# same src/ files are also compiled into the seam objects below with
# different -D flags and must not end up sharing a .o with them.
LOAD_OBJS := $(patsubst $(SRC)/%.c,load_%.o,$(filter %.c,$(LOAD_HELPER_SRC)))

$(LOAD_OBJS): load_%.o: $(SRC)/%.c $(TEST_HEADER_DEPS)
	$(CC) $(ALL_CFLAGS) -c $< -o $@

# Target rules: one static pattern rule builds both load helpers from
# their own .o plus the objects of the shared subset above.
busy multi_process_busy: %: %.o $(LOAD_OBJS)
	$(CC) $(ALL_CFLAGS) $^ $(ALL_LDFLAGS) -o $@

%.o: %.c $(TEST_HEADER_DEPS)
	$(CC) $(ALL_CFLAGS) -c $< -o $@

# Deterministic timing seam (test binary only)
#
# Mirrors tests/CMakeLists.txt: the race tests replace the program's
# sources of non-determinism by renaming those entry points at compile
# time. cpulimit_test.c itself is left alone so it keeps calling the real
# implementations and can forward to them while the seam is inactive. The
# renames are applied only to translation units compiled into this test
# binary; production src/ has no seam awareness.
#
# A file that DEFINES a renamed entry point must not have that rename
# applied, or its own definition would be renamed too and collide with the
# test's replacement. Every source therefore receives all renames except
# the ones it defines; the lists below are the definers.
#
SEAM_ALL_FLAGS := -Dkill=cpulimit_test_kill \
	-Drandom=cpulimit_test_random \
	-Dwaitpid=cpulimit_test_waitpid
# Signals, randomness and child reaping are libc/POSIX symbols that compile
# cleanly as C++ on every supported platform, so they are renamed directly.
# The load average is reached through the project's own wrapper, not the libc
# getloadavg(), so that the uClibc < 1.0.42 fallback stays a plain definition.
SEAM_LOADAVG_FLAGS := -Dcpulimit_getloadavg=cpulimit_test_getloadavg
# libstdc++ then uses the C header directly instead of its "using ::malloc;"
# declaration; other C++ libraries ignore the macro.
SEAM_MALLOC_FLAGS := -Dmalloc=cpulimit_test_malloc \
	-D_GLIBCXX_INCLUDE_NEXT_C_HEADERS=1
SEAM_TIME_ITER_FLAGS := -Dget_current_time=cpulimit_test_get_current_time \
	-Dsleep_timespec=cpulimit_test_sleep_timespec \
	-Dinit_process_iterator=cpulimit_test_init_process_iterator \
	-Dget_next_process=cpulimit_test_get_next_process \
	-Dclose_process_iterator=cpulimit_test_close_process_iterator
SEAM_LIMIT_FLAGS := -Dlimit_process=cpulimit_test_limit_process
SEAM_UPDATE_FLAGS := -Dupdate_process_set=cpulimit_test_update_process_set
SEAM_STARTTIME_FLAGS := -Dget_process_start_time=cpulimit_test_get_process_start_time
# Applied to process_set.c and stopped_pids.c alone, so a test can starve one
# list element without guessing which call it is. Everywhere else allocation
# stays real. add_list_elem() is a project symbol no system header names, so
# the rename compiles as C and as C++ alike.
SEAM_LIST_ELEM_FLAGS := -Dadd_list_elem=cpulimit_test_add_list_elem
# Applied to process_iterator_apple.c alone so the macOS backend's argv[0]
# read error handling can be injected without touching other platforms.
SEAM_SYSCTL_FLAGS := -Dsysctl=cpulimit_test_sysctl

# Everything under src/ except the entry point.
SEAM_SRC := $(filter-out $(SRC)/main.c,$(wildcard $(SRC)/*.c))

# Definers of the clock/sleep/iterator entry points: time_util.c plus the
# platform iterators. process_iterator_common.c only calls them, so it is
# filtered out.
SEAM_TIME_ITER_SRC := $(SRC)/time_util.c \
	$(filter-out $(SRC)/process_iterator_common.c,$(wildcard $(SRC)/process_iterator_*.c))
SEAM_LIMIT_SRC := $(SRC)/limit_process.c
SEAM_UPDATE_SRC := $(SRC)/process_set.c
SEAM_STARTTIME_SRC := $(SRC)/process_iterator_common.c
SEAM_LIST_ELEM_SRC := $(SRC)/process_set.c $(SRC)/stopped_pids.c
SEAM_LOADAVG_SRC := $(SRC)/util.c
# util.c also receives the malloc rename while keeping its own getloadavg().
SEAM_MALLOC_SRC := $(SRC)/child_exec.c $(SRC)/util.c

SEAM_OBJS := $(SEAM_SRC:$(SRC)/%.c=%.o)

# One rule for all of them: each file gets every rename except its own.
$(SEAM_OBJS): %.o: $(SRC)/%.c $(TEST_HEADER_DEPS)
	$(CC) $(ALL_CFLAGS) $(SEAM_ALL_FLAGS) $(if $(filter $<,$(SEAM_LOADAVG_SRC)),,$(SEAM_LOADAVG_FLAGS)) $(if $(filter $<,$(SEAM_TIME_ITER_SRC)),,$(SEAM_TIME_ITER_FLAGS)) $(if $(filter $<,$(SEAM_LIMIT_SRC)),,$(SEAM_LIMIT_FLAGS)) $(if $(filter $<,$(SEAM_UPDATE_SRC)),,$(SEAM_UPDATE_FLAGS)) $(if $(filter $<,$(SEAM_STARTTIME_SRC)),,$(SEAM_STARTTIME_FLAGS)) $(if $(filter $<,$(SEAM_LIST_ELEM_SRC)),$(SEAM_LIST_ELEM_FLAGS)) $(if $(filter $<,$(SEAM_MALLOC_SRC)),$(SEAM_MALLOC_FLAGS)) $(if $(filter $(SRC)/process_iterator_apple.c,$<),$(SEAM_SYSCTL_FLAGS)) -c $< -o $@

cpulimit_test: cpulimit_test.o $(SEAM_OBJS)
	$(CC) $(ALL_CFLAGS) $^ $(ALL_LDFLAGS) -o $@

# Clean target
clean:
	rm -f *~ *.o *.json $(TARGETS) $(CPPCHECK_REPORT) $(CLANG_TIDY_REPORT)

# Format source files with clang-format
format: $(wildcard *.c *.h)
	@command -v clang-format >/dev/null 2>&1 || { \
	echo "clang-format is not installed. Please install it to format the code."; \
	exit 1; \
	}
	clang-format -i $^
	@echo "Source files formatted successfully."

# Check source files with cppcheck
check: $(wildcard *.c *.h) clean
	$(call require-tool,bear)
	$(call require-tool,cppcheck)
	$(call require-tool,clang-tidy)
	bear --force-wrapper -- $(MAKE) all 2>/dev/null || \
	bear -- $(MAKE) all
	cppcheck $(CPPCHECK_OPTS) 2>"$(CPPCHECK_REPORT)" || exit 1
	@echo "See $(shell pwd)/$(CPPCHECK_REPORT) for cppcheck report."
	clang-tidy $(CLANG_TIDY_OPTS) *.c >"$(CLANG_TIDY_REPORT)" || exit 1
	@echo "See $(shell pwd)/$(CLANG_TIDY_REPORT) for clang-tidy report."
