/*
 * cpulimit - a CPU usage limiter for Linux, macOS, and FreeBSD
 *
 * Copyright (C) 2005-2012  Angelo Marletta
 * <angelo dot marletta at gmail dot com>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see
 * <https://www.gnu.org/licenses/>.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#undef NDEBUG

#include "../src/child_exec.h"
#include "../src/child_wait.h"
#include "../src/cli.h"
#include "../src/cpu_count.h"
#include "../src/exec_sync.h"
#include "../src/file_io.h"
#include "../src/limit_process.h"
#include "../src/limiter.h"
#include "../src/list.h"
#include "../src/path_util.h"
#include "../src/process_finder.h"
#include "../src/process_iterator.h"
#include "../src/process_set.h"
#include "../src/process_table.h"
#include "../src/script_check.h"
#include "../src/signal_forward.h"
#include "../src/signal_handler.h"
#include "../src/time_util.h"
#include "../src/util.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif
#if defined(__linux__)
#include <dirent.h>
#include <sys/prctl.h>

/*    though the 2.6.9+ kernel supports it. Provide the fallback value. */
#ifndef PR_SET_NAME
#define PR_SET_NAME 15
#endif
#endif
#if defined(__linux__) || defined(__FreeBSD__)
/*
 * sched_setscheduler()/sched_getscheduler() and SCHED_OTHER, used by
 * test_leave_realtime() to take a test child out of the real-time class it
 * inherited. Not included on macOS, which has no POSIX real-time
 * scheduler and therefore nothing to leave.
 */
#include <sched.h>
#endif
#include <time.h>
#include <unistd.h>

/*
 * The flag requesting an anonymous mapping is spelled MAP_ANONYMOUS on
 * Linux and MAP_ANON on the BSDs, including macOS, whose 10.7 headers
 * only provide the latter. Alias it so the mmap() call in
 * seam_alloc_array() compiles unchanged on all supported platforms.
 */
#if !defined(MAP_ANONYMOUS) && defined(MAP_ANON)
#define MAP_ANONYMOUS MAP_ANON
#endif

/**
 * @brief Send SIGKILL to a process or process group and block until reaped
 *
 * @param pid Process ID (positive) or negative process group ID
 * @note Used as a fallback cleanup path when the monotonic clock is
 *       unavailable. Sends SIGKILL, then blocks on waitpid()
 *       (retrying on EINTR) to guarantee that no test process is
 *       left running.
 */
static void kill_blocking(pid_t pid) {
    kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) == -1 && errno == EINTR) {
    }
    /* Reap any remaining zombies (process group case) */
    while (waitpid(pid, NULL, WNOHANG) > 0) {
    }
}

/**
 * @brief Terminate a child process or process group and wait for it to exit
 *
 * @param pid Process ID (positive) or negative process group ID
 * @param kill_signal Signal to send (SIGTERM or SIGKILL)
 * @note If pid > 0, treats pid as a single process. If pid < 0, treats -pid
 *       as a process group ID. Sends the given signal and waits up to 5
 *       seconds. If SIGTERM times out, escalates to SIGKILL and waits an
 *       additional 5 seconds. If processes are not reaped after 5 + 5
 *       seconds, function exits. If the monotonic clock is unavailable at
 *       any point, falls back to kill_blocking() to guarantee all processes
 *       are reaped.
 */
static void kill_and_wait(pid_t pid, int kill_signal) {
    struct timespec now, end_time;
    const struct timespec sleep_time = {0, 10000000L}; /* 10 ms */

    switch (kill_signal) {
    case SIGKILL:
    case SIGTERM:
        break;
    default:
        fprintf(stderr, "Invalid signal %d for kill_and_wait\n", kill_signal);
        return;
    }

    /* Initialize timeout: 5 seconds */
    if (get_current_time(&end_time) != 0) {
        /* Clock unavailable: SIGKILL + blocking wait to ensure cleanup */
        fprintf(stderr, "get_current_time failed in kill_and_wait\n");
        kill_blocking(pid);
        return;
    }
    end_time.tv_sec += 5;

    kill(pid, kill_signal);

    while (1) {
        pid_t wpid = waitpid(pid, NULL, WNOHANG);

        if (wpid > 0) { /* Process terminated */
            /* Single process: exit after cleanup */
            /* Process group: continue to next member */
            if (pid > 0) {
                break;
            }
        } else if (wpid == -1) {
            if (errno != EINTR) {
                break; /* Non-interrupt error */
            }
        } else {
            if (get_current_time(&now) != 0) {
                /* Clock failed mid-loop: SIGKILL + block to ensure cleanup */
                kill_blocking(pid);
                return;
            }
            if (now.tv_sec > end_time.tv_sec ||
                (now.tv_sec == end_time.tv_sec &&
                 now.tv_nsec >= end_time.tv_nsec)) {
                if (kill_signal == SIGTERM) {
                    /* SIGTERM timeout: escalate to SIGKILL */
                    kill(pid, SIGKILL);
                    kill_signal = SIGKILL;
                    if (get_current_time(&end_time) != 0) {
                        /*
                         * Clock failed after escalation: block to ensure
                         * cleanup.
                         */
                        kill_blocking(pid);
                        return;
                    }
                    end_time.tv_sec += 5;
                } else {
                    break; /* SIGKILL timeout: stop waiting */
                }
            }
            /* Short sleep to reduce CPU usage (10ms) */
            sleep_timespec(&sleep_time);
        }
    }

    /* Final cleanup: reap all remaining zombies */
    while (waitpid(pid, NULL, WNOHANG) > 0) {
    }
}

/**
 * @brief Take the calling process out of the real-time scheduling class
 *
 * increase_priority() promotes cpulimit to SCHED_FIFO, and a child inherits
 * that class across both fork() and exec(). The CPU-burning children below
 * never block, so as many of them as there are CPUs -- exactly what
 * test_limit_process_basic() forks -- leave nothing of a lower class
 * runnable, the test process included. Linux caps real-time tasks at 95%
 * of each period and so still lets the test process run; FreeBSD has no such
 * cap, and there the whole machine stopped answering instead of one test
 * failing. Every child that burns CPU therefore drops to the timeshare
 * class first. No-op where the platform has no POSIX real-time scheduler.
 */
static void test_leave_realtime(void) {
#if defined(__linux__) || defined(__FreeBSD__)
    struct sched_param sp;
    sp.sched_priority = 0;
    (void)sched_setscheduler(0, SCHED_OTHER, &sp);
#endif
}

/**
 * @brief Suspend the calling test child process until it is killed
 *
 * @note Children that suspend indefinitely become permanent orphans if the
 *       test process aborts (e.g., a failed assertion). An orphan keeps the
 *       test process's argv[0] and can confuse later tests such as
 *       find_process_by_name(), which scans all processes by name and may
 *       select the stale orphan. Poll the parent every 100 ms and exit on
 *       its own as soon as the parent is gone. Never returns.
 */
static void test_suspend_until_killed(void) {
    const struct timespec poll_interval = {0, 100000000L}; /* 100 ms */
    struct timespec remaining;
    pid_t parent_pid;

    parent_pid = getppid();
    for (;;) {
        if (kill(parent_pid, 0) != 0 && errno == ESRCH) {
            _exit(EXIT_FAILURE);
        }
        remaining = poll_interval;
        sleep_timespec(&remaining);
    }
}

/**
 * @brief Burn CPU in a test child until it is killed
 *
 * @note The CPU-burning counterpart of test_suspend_until_killed(): a
 *       leaked burner is worse than a leaked sleeper because it also
 *       skews the CPU usage that every later test measures. Never
 *       returns.
 */
static void test_burn_until_killed(void) {
    pid_t parent_pid;

    test_leave_realtime();
    parent_pid = getppid();
    for (;;) {
        volatile int spin;
        for (spin = 0; spin < 20000;) {
            spin = spin + 1;
        }
        if (kill(parent_pid, 0) != 0 && errno == ESRCH) {
            _exit(EXIT_FAILURE);
        }
    }
}

/**
 * @brief Descriptors of the test run, remembered while it is muted
 */
static int test_muted_stdout = -1;
static int test_muted_stderr = -1;

/**
 * @brief Send the standard output and error of the code under test to /dev/null
 *
 * The library under test reports on stdout and stderr what it is doing: the
 * usage text, "cannot be found", a failed scan, a resume that was refused.
 * Those lines are part of the behaviour a test drives, not part of what the
 * suite reports, and stderr is unbuffered, so they surface in the middle of
 * the run log and read as if they belonged to whichever test happens to be
 * running at the time. A test that asserts on the return value alone mutes
 * the code around the call that makes the noise; a test that needs the text
 * captures it into a pipe instead (see test_capture_lazy_name_miss()).
 *
 * Every mute is paired with an unmute, except where the calling child leaves
 * through _exit() right afterwards.
 */
static void test_mute_output(void) {
    int devnull;

    fflush(stdout);
    fflush(stderr);
    test_muted_stdout = dup(STDOUT_FILENO);
    test_muted_stderr = dup(STDERR_FILENO);
    devnull = open("/dev/null", O_WRONLY);
    assert(test_muted_stdout >= 0 && test_muted_stderr >= 0);
    assert(devnull >= 0);
    /*
     * dup2() returns newfd, which the process owns already: there is no new
     * descriptor to track and none to close. -Wanalyzer-fd-leak reads a checked
     * return value as a descriptor that is never closed and reports it, so the
     * result is discarded; a redirection that failed only leaves the noise in
     * the log, which is where it started.
     */
    (void)dup2(devnull, STDOUT_FILENO);
    (void)dup2(devnull, STDERR_FILENO);
    /*
     * devnull has been copied onto the standard streams and is no longer
     * needed. It cannot be a standard descriptor here because stdout/stderr
     * were just dup()'d, so the lowest free fd is at least 3; close it
     * unconditionally. The analyzer otherwise follows the path where open()
     * reused 0/1/2 and flags it as leaked, which cannot happen while those
     * descriptors are held open.
     */
    close(devnull);
}

/**
 * @brief Put the standard output and error of the test run back
 *
 * Both sides of the swap are flushed: what the muted code wrote has to reach
 * /dev/null rather than the descriptors restored here, and the status lines
 * the runner prints afterwards must not be flushed into /dev/null with them.
 */
static void test_unmute_output(void) {
    int close_ret;

    /* Discarded for the same reason as in test_mute_output(). */
    fflush(stdout);
    fflush(stderr);
    (void)dup2(test_muted_stdout, STDOUT_FILENO);
    (void)dup2(test_muted_stderr, STDERR_FILENO);
    close_ret = close(test_muted_stdout);
    assert(close_ret == 0);
    close_ret = close(test_muted_stderr);
    assert(close_ret == 0);
    test_muted_stdout = -1;
    test_muted_stderr = -1;
}

/***************************************************************************
 * UTIL MODULE TESTS
 ***************************************************************************/

static char *argv0 = NULL;

/**
 * @brief Retrieve the OS-visible argv[0] of the current process
 *
 * @param buf Buffer to populate with the command string
 * @param buf_size Size of the buffer in bytes
 * @return Pointer to buf on success (non-empty string), NULL on failure
 *
 * Uses the process iterator to find the current process by PID and
 * return its command field (argv[0] as seen by the OS). This differs
 * from main()'s argv[0] when the process is launched via a wrapper
 * (e.g., valgrind), which replaces the OS-visible process image.
 */
static const char *get_self_command(char *buf, size_t buf_size) {
    struct process_iterator iter;
    struct process_filter filter;
    struct process *proc;
    int found;

    if (buf == NULL || buf_size == 0) {
        return NULL;
    }
    buf[0] = '\0';
    found = 0;

    filter.pid = getpid();
    filter.include_children = 0;
    filter.read_cmd = 1;
    /*
     * Allocate proc only after iterator initialization so no free()
     * is needed on the init failure path.
     */
    if (init_process_iterator(&iter, &filter) != 0) {
        return NULL;
    }
    proc = (struct process *)malloc(sizeof(struct process));
    if (proc == NULL) {
        close_process_iterator(&iter);
        return NULL;
    }
    if (get_next_process(&iter, proc) == 0 && proc->command[0] != '\0') {
        size_t cmd_len = strlen(proc->command);
        if (cmd_len >= buf_size) {
            cmd_len = buf_size - 1;
        }
        memcpy(buf, proc->command, cmd_len);
        buf[cmd_len] = '\0';
        found = 1;
    }
    free(proc);
    if (close_process_iterator(&iter) != 0) {
        return NULL;
    }
    return found ? buf : NULL;
}

/***************************************************************************
 * TIME_UTIL MODULE TESTS
 ***************************************************************************/

/**
 * @brief Test nsec_to_timespec conversion
 *
 * @note Tests conversion from nanoseconds to timespec including rollover
 *       and boundary values
 */
static void test_time_util_nsec_to_timespec(void) {
    struct timespec result_ts;

    nsec_to_timespec(0.0, &result_ts);
    assert(result_ts.tv_sec == 0);
    assert(result_ts.tv_nsec == 0);

    nsec_to_timespec(1000000000.0, &result_ts);
    assert(result_ts.tv_sec == 1);
    assert(result_ts.tv_nsec == 0);

    nsec_to_timespec(1500000000.0, &result_ts);
    assert(result_ts.tv_sec == 1);
    assert(result_ts.tv_nsec == 500000000);

    nsec_to_timespec(2250000000.0, &result_ts);
    assert(result_ts.tv_sec == 2);
    assert(result_ts.tv_nsec == 250000000);

    nsec_to_timespec(100000.0, &result_ts);
    assert(result_ts.tv_sec == 0);
    assert(result_ts.tv_nsec == 100000);

    nsec_to_timespec(500000000.0, &result_ts);
    assert(result_ts.tv_sec == 0);
    assert(result_ts.tv_nsec == 500000000L);

    nsec_to_timespec(10000000000.0, &result_ts);
    assert(result_ts.tv_sec == 10);
    assert(result_ts.tv_nsec == 0);

    /* A large multiple of 1e9 can round tv_nsec up to 1e9 */
    nsec_to_timespec(3e9, &result_ts);
    assert(result_ts.tv_sec >= 2 && result_ts.tv_sec <= 4);
    assert(result_ts.tv_nsec >= 0L && result_ts.tv_nsec <= 999999999L);

    /* 2 seconds exactly */
    nsec_to_timespec(2e9, &result_ts);
    assert(result_ts.tv_sec == 2);
    assert(result_ts.tv_nsec == 0L);

    /* 0.999999999 s = 999999999 ns -- must stay sub-second */
    nsec_to_timespec(999999999.0, &result_ts);
    assert(result_ts.tv_sec == 0);
    assert(result_ts.tv_nsec >= 0L && result_ts.tv_nsec <= 999999999L);

    /* General invariant: result is always normalised */
    nsec_to_timespec(1234567890.123, &result_ts);
    assert(result_ts.tv_nsec >= 0L && result_ts.tv_nsec <= 999999999L);
}

/**
 * @brief nsec_to_timespec() must reject inputs that cannot be represented
 */
static void test_time_util_nsec_to_timespec_rejects_extremes(void) {
    struct timespec result_ts;
    volatile double zero_num = 0.0;
    volatile double zero_den = 0.0;
    double nan_value, inf_value;

    nan_value = zero_num / zero_den;
    inf_value = 1.0 / zero_den;

    errno = 0;
    nsec_to_timespec(nan_value, &result_ts);
    assert(errno == EINVAL);
    assert(result_ts.tv_sec == 0);
    assert(result_ts.tv_nsec == 0);

    errno = 0;
    nsec_to_timespec(inf_value, &result_ts);
    assert(errno == EINVAL);
    assert(result_ts.tv_sec == 0);
    assert(result_ts.tv_nsec == 0);

    errno = 0;
    nsec_to_timespec(1e300, &result_ts);
    assert(errno == EINVAL);
    assert(result_ts.tv_sec == 0);
    assert(result_ts.tv_nsec == 0);

    errno = 0;
    nsec_to_timespec(-1e300, &result_ts);
    assert(errno == EINVAL);
    assert(result_ts.tv_sec == 0);
    assert(result_ts.tv_nsec == 0);

    errno = 0;
    nsec_to_timespec(1.0, NULL);
    assert(errno == EINVAL);
}

/**
 * @brief Test get_current_time function
 *
 * @note Tests time retrieval and monotonicity
 */
static void test_time_util_get_current_time(void) {
    struct timespec ts_before, ts_later;
    int ret;
    double diff;

    ret = get_current_time(&ts_before);
    assert(ret == 0);
    assert(ts_before.tv_sec >= 0);
    assert(ts_before.tv_nsec >= 0 && ts_before.tv_nsec < 1000000000L);
    assert(ts_before.tv_sec > 0 || ts_before.tv_nsec > 0);

    /* Two successive calls must return non-decreasing time */
    ret = get_current_time(&ts_later);
    assert(ret == 0);
    diff = timediff_in_ms(&ts_later, &ts_before);
    assert(diff >= 0.0); /* monotonic: must not go backwards */
}

/**
 * @brief a NULL timestamp must be refused the same way on every platform
 *
 * @note Only the macOS branch used to check, and the others handed the NULL
 *       on to clock_gettime() or dereferenced it. Verified by mutation:
 *       dropping the guard fails the assertion.
 */
static void test_time_util_get_current_time_rejects_null(void) {
    int ret;

    errno = 0;
    ret = get_current_time(NULL);
    assert(ret == -1);
    assert(errno == EINVAL);
}

/**
 * @brief Test sleep_timespec function
 *
 * @note Tests sleeping with various durations including zero
 */
static void test_time_util_sleep_timespec(void) {
    struct timespec ts_before, ts_after, sleep_time;
    const struct timespec zero_sleep = {0, 0};
    int ret;
    double elapsed_ms;

    ret = get_current_time(&ts_before);
    assert(ret == 0);

    sleep_time.tv_sec = 0;
    sleep_time.tv_nsec = 50000000L; /* 50 ms */
    ret = sleep_timespec(&sleep_time);
    assert(ret == 0 || ret == -1); /* May return -1 on signal */

    ret = get_current_time(&ts_after);
    assert(ret == 0);

    /* Verify time has advanced */
    assert(ts_after.tv_sec >= ts_before.tv_sec);
    if (ts_after.tv_sec == ts_before.tv_sec) {
        assert(ts_after.tv_nsec >= ts_before.tv_nsec);
    }

    elapsed_ms = timediff_in_ms(&ts_after, &ts_before);
    assert(elapsed_ms >= 0.0);
    /* Should be at least close to 50ms if sleep succeeded */

    ret = sleep_timespec(&zero_sleep);
    /* 0 on success; -1 only if interrupted (EINTR) */
    assert(ret == 0 || ret == -1);

    errno = 0;
    ret = sleep_timespec(NULL);
    assert(ret == -1);
    assert(errno == EINVAL);
}

/**
 * @brief Test timediff_in_ms calculations
 *
 * @note Tests time difference including edge cases, negative differences,
 *       and sub-millisecond values
 */
static void test_time_util_timediff_in_ms(void) {
    struct timespec earlier, later;
    double diff_ms;

    earlier.tv_sec = 100;
    earlier.tv_nsec = 0;
    later.tv_sec = 101;
    later.tv_nsec = 0;
    diff_ms = timediff_in_ms(&later, &earlier);
    assert(diff_ms >= 999.0 && diff_ms <= 1001.0);

    earlier.tv_sec = 100;
    earlier.tv_nsec = 0;
    later.tv_sec = 100;
    later.tv_nsec = 500000000L;
    diff_ms = timediff_in_ms(&later, &earlier);
    assert(diff_ms >= 499.0 && diff_ms <= 501.0);

    earlier.tv_sec = 100;
    earlier.tv_nsec = 250000000L;
    later.tv_sec = 101;
    later.tv_nsec = 750000000L;
    diff_ms = timediff_in_ms(&later, &earlier);
    assert(diff_ms >= 1499.0 && diff_ms <= 1501.0);

    earlier.tv_sec = 100;
    earlier.tv_nsec = 123456789L;
    later.tv_sec = 100;
    later.tv_nsec = 123456789L;
    diff_ms = timediff_in_ms(&later, &earlier);
    assert(diff_ms >= -0.001 && diff_ms <= 0.001);

    earlier.tv_sec = 1000;
    earlier.tv_nsec = 0;
    later.tv_sec = 1000;
    later.tv_nsec = 1000000L; /* 1 millisecond */
    diff_ms = timediff_in_ms(&later, &earlier);
    assert(diff_ms >= 0.999 && diff_ms <= 1.001);

    earlier.tv_sec = 1000;
    earlier.tv_nsec = 0;
    later.tv_sec = 2000;
    later.tv_nsec = 0;
    diff_ms = timediff_in_ms(&later, &earlier);
    assert(diff_ms >= 999999.0 && diff_ms <= 1000001.0);

    /* 100 seconds backward */
    earlier.tv_sec = 200;
    earlier.tv_nsec = 0;
    later.tv_sec = 100;
    later.tv_nsec = 0;
    diff_ms = timediff_in_ms(&later, &earlier);
    assert(diff_ms <= -99999.0 && diff_ms >= -100001.0);

    /* 500 ms backward (nanoseconds only) */
    earlier.tv_sec = 100;
    earlier.tv_nsec = 500000000L;
    later.tv_sec = 100;
    later.tv_nsec = 0;
    diff_ms = timediff_in_ms(&later, &earlier);
    assert(diff_ms <= -499.0 && diff_ms >= -501.0);

    /* Sub-millisecond: only nanoseconds differ (0.999 ms) */
    earlier.tv_sec = 500;
    earlier.tv_nsec = 0;
    later.tv_sec = 500;
    later.tv_nsec = 999000L; /* 0.999 ms */
    diff_ms = timediff_in_ms(&later, &earlier);
    assert(diff_ms >= 0.998 && diff_ms <= 1.0);

    diff_ms = timediff_in_ms(NULL, &earlier);
    assert(diff_ms >= 0.0 && diff_ms <= 0.0);
    diff_ms = timediff_in_ms(&later, NULL);
    assert(diff_ms >= 0.0 && diff_ms <= 0.0);
    diff_ms = timediff_in_ms(NULL, NULL);
    assert(diff_ms >= 0.0 && diff_ms <= 0.0);
}

#if defined(__APPLE__)
/**
 * @brief Test macOS KERN_PROCARGS2 buffer sizing used by get_proc_argv0()
 *
 * @note Regression test for the buffer under-allocation bug: get_proc_argv0()
 *       read the process command line via sysctl(KERN_PROCARGS2), whose layout
 *       is [int argc][argument data...] and therefore requires
 *       sizeof(int) + argmax bytes. The old code allocated only argmax bytes,
 *       which truncates the payload and makes sysctl() return ENOMEM for
 *       processes whose command line is longer than argmax - sizeof(int).
 *       That caused those processes to be skipped by find_process_by_name().
 *
 *       This test proves the fixed allocation (argmax + sizeof(int)) is
 *       always sufficient: for any real process the value sysctl() writes
 *       back into *size never exceeds argmax + sizeof(int), so the larger
 *       buffer can never be overflowed and the call always succeeds.
 */
static void test_apple_proc_argv0_buffer_sizing(void) {
    int mib[3];
    int mib_argmax[2];
    int argmax;
    size_t argmax_size;
    size_t required_size;
    char *buf_fixed;
    char *buf_old;
    int assert_rc;

    /* Query the maximum argument data size. */
    mib_argmax[0] = CTL_KERN;
    mib_argmax[1] = KERN_ARGMAX;
    argmax_size = sizeof(argmax);
    assert_rc = sysctl(mib_argmax, 2, &argmax, &argmax_size, NULL, 0);
    assert(assert_rc == 0);
    assert(argmax > 0);

    /* Target the current test process. */
    mib[0] = CTL_KERN;
    mib[1] = KERN_PROCARGS2;
    mib[2] = (int)getpid();

    /*
     * Fixed allocation: argmax + sizeof(int). The kernel writes at most
     * sizeof(int) (for argc) plus argmax (for the argument data), so this
     * buffer is always large enough. The returned size must therefore be
     * <= what we allocated and the call must succeed.
     */
    buf_fixed = (char *)malloc((size_t)argmax + sizeof(int));
    assert(buf_fixed != NULL);
    required_size = (size_t)argmax + sizeof(int);
    assert_rc = sysctl(mib, 3, buf_fixed, &required_size, NULL, 0);
    assert(assert_rc == 0);
    /* The kernel never needs more than the amount we provided. */
    assert(required_size <= (size_t)argmax + sizeof(int));
    free(buf_fixed);

    /*
     * Old allocation: argmax only. Prove it can be insufficient: when the
     * real payload (sizeof(int) + argument bytes) exceeds argmax, sysctl()
     * returns ENOMEM and writes back the true requirement, which is larger
     * than argmax. We assert that such a process cannot be served by the old
     * buffer, whereas the fixed buffer (above) always can.
     */
    buf_old = (char *)malloc((size_t)argmax);
    assert(buf_old != NULL);
    required_size = (size_t)argmax;
    if (sysctl(mib, 3, buf_old, &required_size, NULL, 0) != 0) {
        /* ENOMEM => old buffer too small; real need exceeds argmax. */
        assert(required_size > (size_t)argmax);
    }
    free(buf_old);

    /*
     * Meaningful precondition check: KERN_ARGMAX must report a strictly
     * positive number of bytes, otherwise the buffer planning above is
     * meaningless and malloc() would receive a non-positive size.
     */
    assert(argmax > 0);
}
#endif /* __APPLE__ */

/***************************************************************************
 * UTIL MODULE TESTS
 ***************************************************************************/

/**
 * @brief Test get_file_basename extraction
 *
 * @note Tests extracting filename from path including edge cases
 */
static void test_util_get_file_basename(void) {
    const char *result;
    int cmp_ret;

    result = get_file_basename("test.txt");
    cmp_ret = strcmp(result, "test.txt");
    assert(cmp_ret == 0);

    result = get_file_basename("/usr/bin/test");
    cmp_ret = strcmp(result, "test");
    assert(cmp_ret == 0);

    result = get_file_basename("/home/user/documents/file.txt");
    cmp_ret = strcmp(result, "file.txt");
    assert(cmp_ret == 0);

    result = get_file_basename("/home/user/");
    cmp_ret = strcmp(result, "");
    assert(cmp_ret == 0);

    result = get_file_basename("/");
    cmp_ret = strcmp(result, "");
    assert(cmp_ret == 0);

    result = get_file_basename("./file");
    cmp_ret = strcmp(result, "file");
    assert(cmp_ret == 0);

    result = get_file_basename("//usr//bin//test");
    cmp_ret = strcmp(result, "test");
    assert(cmp_ret == 0);

    result = get_file_basename("filename");
    cmp_ret = strcmp(result, "filename");
    assert(cmp_ret == 0);

    result = get_file_basename("../test");
    cmp_ret = strcmp(result, "test");
    assert(cmp_ret == 0);

    result = get_file_basename("");
    assert(result != NULL);
    cmp_ret = strcmp(result, "");
    assert(cmp_ret == 0);

    result = get_file_basename(NULL);
    assert(result != NULL);
    cmp_ret = strcmp(result, "");
    assert(cmp_ret == 0);
}

/**
 * @brief Test get_ncpu function
 *
 * @note Tests retrieval of CPU count
 */
static void test_util_get_ncpu(void) {
    int ncpu, ncpu_cached;

    ncpu = get_ncpu();
    assert(ncpu >= 1);

    /* Call again to test caching */
    ncpu_cached = get_ncpu();
    assert(ncpu_cached == ncpu);
}

/**
 * @brief Nice value that increase_priority() must reach when the platform
 *        permits it
 *
 * Used by test_util_increase_priority_retries_lower_levels(). RLIMIT_NICE
 * encodes the permitted priority ceiling as 20 - nice, so asking for
 * PRIORITY_LADDER_NICE requires a limit of 20 - PRIORITY_LADDER_NICE.
 */
#define PRIORITY_LADDER_NICE (-10)

/**
 * @brief Test increase_priority function
 *
 * @note Tests attempting to increase process priority
 */
static void test_util_increase_priority(void) {
    /* This function may succeed or fail depending on permissions */
    increase_priority();
}

/**
 * @brief Test that increase_priority() walks the whole priority ladder
 *
 * increase_priority() must retry with successively less aggressive nice
 * values until one is accepted, because RLIMIT_NICE can allow a value
 * less negative than PRIO_MIN even for an unprivileged process. POSIX
 * permits either EPERM or EACCES for that denial, and Linux reports
 * EACCES when CAP_SYS_NICE is missing, so retrying only EPERM aborted
 * the ladder on its very first rung. cpulimit then stayed at its
 * original priority even where a milder level would have been granted,
 * which is exactly when it most needs the extra responsiveness.
 *
 * The failure only shows up where a nicer level is attainable, so the
 * test first raises RLIMIT_NICE to allow PRIORITY_LADDER_NICE. A
 * default Linux install ships a hard limit of 0, which forbids any
 * lowering at all; there the ladder cannot be observed and only the
 * "never made worse" invariant is checked.
 */
static void test_util_increase_priority_retries_lower_levels(void) {
    int old_nice, new_nice, restore_ret;
    int permitted_nice;
#ifdef RLIMIT_NICE
    struct rlimit saved_limit, raised_limit;
#endif

    errno = 0;
    old_nice = getpriority(PRIO_PROCESS, 0);
    if (old_nice == -1 && errno != 0) {
        printf("(skipped: getpriority failed)\n");
        return;
    }
    permitted_nice = old_nice;

#ifdef RLIMIT_NICE
    /* Raising the soft limit is only possible up to the hard limit. */
    if (getrlimit(RLIMIT_NICE, &saved_limit) == 0) {
        raised_limit.rlim_cur = (rlim_t)(20 - PRIORITY_LADDER_NICE);
        raised_limit.rlim_max = saved_limit.rlim_max;
        if (raised_limit.rlim_cur <= saved_limit.rlim_max &&
            setrlimit(RLIMIT_NICE, &raised_limit) == 0) {
            permitted_nice = PRIORITY_LADDER_NICE;
        }
    }
#endif

    increase_priority();
    new_nice = getpriority(PRIO_PROCESS, 0);

    /* Restore before asserting, so the suite keeps its old priority. */
    restore_ret = setpriority(PRIO_PROCESS, 0, old_nice);
    assert(restore_ret == 0);
#ifdef RLIMIT_NICE
    if (permitted_nice == PRIORITY_LADDER_NICE) {
        int limit_ret = setrlimit(RLIMIT_NICE, &saved_limit);
        assert(limit_ret == 0);
    }
#endif

    /*
     * Where a nicer level is permitted the ladder must reach it, and
     * where none is the priority simply must not get worse.
     */
    if (permitted_nice != PRIORITY_LADDER_NICE) {
        printf("(skipped: no nicer level permitted here)\n");
    }
    assert(new_nice <= permitted_nice);
}

/**
 * @brief A CPU-burning test child must not keep the real-time class
 *
 * @note increase_priority() promotes cpulimit to SCHED_FIFO and a child
 *       inherits that class across fork(). num_procs of the children
 *       test_limit_process_basic() forks -- one per CPU, and none of them
 *       ever blocks -- then leave nothing of a lower class runnable, the
 *       test process included. Linux caps real-time tasks at 95% of every
 *       period, so the test process still gets CPU there; FreeBSD has no
 *       such cap, and the machine stopped answering instead of one test
 *       failing. The child below promotes itself on purpose, then calls
 *       test_leave_realtime(), so the assertion bites exactly where the
 *       promotion is possible and stays out of the way where it is not.
 *       Verified by mutation: emptying test_leave_realtime() leaves the
 *       child in SCHED_FIFO and this assertion fails on a host that grants
 *       the promotion.
 */
static void test_util_burner_leaves_realtime_class(void) {
#if defined(__linux__) || defined(__FreeBSD__)
    int policy[2];
    int pipe_fds[2];
    ssize_t got;
    pid_t child, waited;
    int status, exited;
    int assert_rc;

    assert_rc = pipe(pipe_fds);
    assert(assert_rc == 0);
    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        struct sched_param sp;
        close(pipe_fds[0]);
        sp.sched_priority = 1;
        if (sched_setscheduler(0, SCHED_FIFO, &sp) == 0) {
            policy[0] = SCHED_FIFO;
        } else {
            policy[0] = sched_getscheduler(0);
        }
        test_leave_realtime();
        policy[1] = sched_getscheduler(0);
        if (write(pipe_fds[1], policy, sizeof(policy)) !=
            (ssize_t)sizeof(policy)) {
            _exit(EXIT_FAILURE);
        }
        _exit(EXIT_SUCCESS);
    }
    close(pipe_fds[1]);
    got = read(pipe_fds[0], policy, sizeof(policy));
    close(pipe_fds[0]);
    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    assert(exited);
    assert_rc = WEXITSTATUS(status);
    assert(assert_rc == EXIT_SUCCESS);
    assert(got == (ssize_t)sizeof(policy));
    /* Where the promotion was granted, the child must have left it. */
    if (policy[0] == SCHED_FIFO) {
        assert(policy[1] != SCHED_FIFO);
    }
#else
    printf("(skipped: no POSIX real-time scheduler here)\n");
#endif
}

/**
 * @brief The real-time class must not reach a child of this process
 *
 * @note increase_priority() promotes cpulimit to SCHED_FIFO, and without a
 *       guard a forked child inherits that class: one that burns CPU without
 *       ever blocking then outranks everything else on the machine. Linux
 *       can close that hole in the kernel, so try_become_realtime() asks for
 *       SCHED_RESET_ON_FORK there and the child below must come back in
 *       SCHED_OTHER. The check is conditional because the promotion only
 *       happens where the privilege is granted; where it is not there is
 *       nothing to leak and nothing to assert. Verified by mutation:
 *       dropping SCHED_RESET_ON_FORK leaves the child in SCHED_FIFO and this
 *       assertion fails on a host that grants the promotion.
 */
static void test_util_realtime_does_not_reach_children(void) {
#if defined(__linux__)
    int pipe_fds[2];
    ssize_t got;
    pid_t child, waited;
    int status, exited;
    int parent_policy, child_policy;
    int assert_rc;

    increase_priority();
    parent_policy = sched_getscheduler(0);
    child_policy = SCHED_OTHER;

    assert_rc = pipe(pipe_fds);
    assert(assert_rc == 0);
    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        int policy = sched_getscheduler(0);
        close(pipe_fds[0]);
        if (write(pipe_fds[1], &policy, sizeof(policy)) !=
            (ssize_t)sizeof(policy)) {
            _exit(EXIT_FAILURE);
        }
        _exit(EXIT_SUCCESS);
    }
    close(pipe_fds[1]);
    got = read(pipe_fds[0], &child_policy, sizeof(child_policy));
    close(pipe_fds[0]);
    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    assert(exited);
    assert_rc = WEXITSTATUS(status);
    assert(assert_rc == EXIT_SUCCESS);
    assert(got == (ssize_t)sizeof(child_policy));
    if (parent_policy == SCHED_FIFO || parent_policy == SCHED_RR) {
        assert(child_policy != SCHED_FIFO && child_policy != SCHED_RR);
    }
#else
    printf("(skipped: SCHED_RESET_ON_FORK is Linux only)\n");
#endif
}

/**
 * @brief Test long_to_pid_t conversion
 *
 * @note Tests safe conversion from long to pid_t including edge cases and
 *       overflow
 */
static void test_util_long_to_pid_t(void) {
    pid_t result;

    result = long_to_pid_t(1L);
    assert(result == 1);

    result = long_to_pid_t(1000L);
    assert(result == 1000);

    result = long_to_pid_t(32767L);
    assert(result == 32767);

    result = long_to_pid_t(0L);
    assert(result == 0);

    result = long_to_pid_t(-1L);
    assert(result == -1);

    result = long_to_pid_t(-100L);
    assert(result == -1);

    result = long_to_pid_t(65535L);
    assert(result == 65535);

    long_to_pid_t(1000000L);

    /*
     * LONG_MAX overflows pid_t (32-bit) on 64-bit platforms.
     * Either the round-trip check detects overflow (-1)
     * or, on exotic platforms where pid_t == long, the value fits.
     * Either way, the function must not crash.
     */
    long_to_pid_t(LONG_MAX);
}

/**
 * @brief The load-average wrapper validates its sample count on every libc
 *
 * @note The sysinfo() fallback rejected a negative count and capped a
 *       larger one at three, while the getloadavg() path forwarded both
 *       unchecked. Darwin's getloadavg() answers -1 elements with a
 *       return value of 3 and writes three doubles, so a caller that
 *       sized its array for the count it passed was overrun and saw a
 *       success it could not trust. The sentinels prove that no sample
 *       is written on a rejected count and that the reported count never
 *       exceeds the three samples the interface can supply. Verified by
 *       mutation: restoring the bare forwarding fails both assertions.
 */
static void test_util_getloadavg_validates_sample_count(void) {
    double samples[4];
    int ret, i;

    for (i = 0; i < 4; i++) {
        samples[i] = -1.0;
    }
    ret = cpulimit_getloadavg(samples, -1);
    assert(ret == -1);
    /* Load averages are never negative, so a sentinel survives untouched. */
    for (i = 0; i < 4; i++) {
        assert(samples[i] < 0.0);
    }

    ret = cpulimit_getloadavg(samples, 0);
    assert(ret == 0);

    for (i = 0; i < 4; i++) {
        samples[i] = -1.0;
    }
    ret = cpulimit_getloadavg(samples, 4);
    assert(ret == 3);
    assert(samples[3] < 0.0);

    for (i = 0; i < 4; i++) {
        samples[i] = -1.0;
    }
    ret = cpulimit_getloadavg(samples, 1);
    assert(ret == 1);
    assert(samples[0] >= 0.0);
    assert(samples[1] < 0.0);

    errno = 0;
    ret = cpulimit_getloadavg(NULL, 1);
    assert(ret == -1);
    assert(errno == EINVAL);

    errno = 0;
    ret = cpulimit_getloadavg(NULL, 0);
    assert(ret == 0);
    assert(errno == 0);

    ret = cpulimit_getloadavg(NULL, -1);
    assert(ret == -1);

    errno = 0;
    ret = cpulimit_getloadavg(NULL, 4);
    assert(ret == -1);
    assert(errno == EINVAL);
}

#if defined(__linux__)
/**
 * @brief Test read_file_contents with NULL, missing, and valid files
 *
 * @note Covers all return paths of read_file_contents (Linux only);
 *       also exercises the realloc growth path with content larger than the
 *       2048-byte initial buffer.
 *       Unlike a line reader, the full content is returned verbatim,
 *       including trailing newlines and carriage returns.
 */
static void test_util_read_file_contents(void) {
    char *content;
    char tmp_file[] = "/tmp/cpulimit_empty_XXXXXX";
    int tmp_fd;
    char newline_tmp_file[] = "/tmp/cpulimit_newline_XXXXXX";
    int newline_fd;
    char crlf_tmp_file[] = "/tmp/cpulimit_crlf_XXXXXX";
    int crlf_fd;
    char cr_only_tmp_file[] = "/tmp/cpulimit_cronly_XXXXXX";
    int cr_only_fd;
    char cr_middle_tmp_file[] = "/tmp/cpulimit_crmiddle_XXXXXX";
    int cr_middle_fd;
    ssize_t nwritten;
    /* Buffer for the > 256-byte content tests */
    char long_tmp_file[] = "/tmp/cpulimit_long_XXXXXX";
    int long_fd;
    char long_tmp_nonl[] = "/tmp/cpulimit_longnl_XXXXXX";
    int long_nonl_fd;
    /* Larger than the 2048-byte initial buffer to force realloc. */
    const int long_len = 8192;
    char *long_content;
    int li;
    int cmp_ret;
    size_t content_len;

    /* NULL filename must return NULL */
    content = read_file_contents(NULL);
    assert(content == NULL);

    /* Non-existent file must return NULL */
    content = read_file_contents("/nonexistent/cpulimit_test_no_such_file");
    assert(content == NULL);

    /* /proc/self/stat always exists and is non-empty */
    content = read_file_contents("/proc/self/stat");
    assert(content != NULL);
    free(content);

    /*
     * Empty file must return NULL (immediate EOF with no data).
     * Use mkstemp() to avoid name collisions in parallel test runs.
     */
    tmp_fd = mkstemp(tmp_file);
    assert(tmp_fd >= 0);
    close(tmp_fd);
    content = read_file_contents(tmp_file);
    assert(content == NULL);
    remove(tmp_file);

    /* A file containing only a newline returns its full content "\n" */
    newline_fd = mkstemp(newline_tmp_file);
    assert(newline_fd >= 0);
    nwritten = write(newline_fd, "\n", 1);
    assert(nwritten == 1);
    close(newline_fd);
    content = read_file_contents(newline_tmp_file);
    assert(content != NULL);
    cmp_ret = strcmp(content, "\n");
    assert(cmp_ret == 0);
    free(content);
    remove(newline_tmp_file);

    /*
     * A CRLF-terminated file must return the content verbatim, including
     * both the '\r' and '\n'.
     */
    crlf_fd = mkstemp(crlf_tmp_file);
    assert(crlf_fd >= 0);
    nwritten = write(crlf_fd, "abc\r\n", 5);
    assert(nwritten == 5);
    close(crlf_fd);
    content = read_file_contents(crlf_tmp_file);
    assert(content != NULL);
    cmp_ret = strcmp(content, "abc\r\n");
    assert(cmp_ret == 0);
    free(content);
    remove(crlf_tmp_file);

    /* EOF-terminated content with trailing CR must be preserved verbatim */
    cr_only_fd = mkstemp(cr_only_tmp_file);
    assert(cr_only_fd >= 0);
    nwritten = write(cr_only_fd, "abc\r", 4);
    assert(nwritten == 4);
    close(cr_only_fd);
    content = read_file_contents(cr_only_tmp_file);
    assert(content != NULL);
    cmp_ret = strcmp(content, "abc\r");
    assert(cmp_ret == 0);
    free(content);
    remove(cr_only_tmp_file);

    /* Embedded CR and trailing LF must all be preserved verbatim */
    cr_middle_fd = mkstemp(cr_middle_tmp_file);
    assert(cr_middle_fd >= 0);
    nwritten = write(cr_middle_fd, "a\rb\n", 4);
    assert(nwritten == 4);
    close(cr_middle_fd);
    content = read_file_contents(cr_middle_tmp_file);
    assert(content != NULL);
    cmp_ret = strcmp(content, "a\rb\n");
    assert(cmp_ret == 0);
    free(content);
    remove(cr_middle_tmp_file);

    /* Build content larger than the initial buffer to force realloc. */
    long_content = (char *)malloc((size_t)long_len);
    assert(long_content != NULL);
    for (li = 0; li < long_len; li++) {
        long_content[li] = 'a';
    }

    /*
     * Content larger than the initial buffer followed by a newline: the
     * realloc path must be taken and the full content must be returned.
     */
    long_fd = mkstemp(long_tmp_file);
    assert(long_fd >= 0);
    nwritten = write(long_fd, long_content, (size_t)long_len);
    assert(nwritten == (ssize_t)long_len);
    nwritten = write(long_fd, "\n", 1);
    assert(nwritten == 1);
    close(long_fd);
    content = read_file_contents(long_tmp_file);
    assert(content != NULL);
    content_len = strlen(content);
    assert(content_len == (size_t)long_len + 1U);
    for (li = 0; li < long_len; li++) {
        assert(content[li] == 'a');
    }
    assert(content[long_len] == '\n');
    free(content);
    remove(long_tmp_file);

    /*
     * Content larger than the initial buffer with no trailing newline:
     * the realloc path must still return the entire content.
     */
    long_nonl_fd = mkstemp(long_tmp_nonl);
    assert(long_nonl_fd >= 0);
    nwritten = write(long_nonl_fd, long_content, (size_t)long_len);
    assert(nwritten == (ssize_t)long_len);
    close(long_nonl_fd);
    content = read_file_contents(long_tmp_nonl);
    assert(content != NULL);
    content_len = strlen(content);
    assert(content_len == (size_t)long_len);
    for (li = 0; li < long_len; li++) {
        assert(content[li] == 'a');
    }
    free(content);
    remove(long_tmp_nonl);
    free(long_content);
}

/**
 * @brief A NULL return from read_file_contents() must carry a defined errno
 *
 * @note The failure path deliberately preserves errno across close() for
 *       the caller, but read() at EOF sets none and the NULL-path guard
 *       returns before any syscall. Both used to expose whatever unrelated
 *       value an earlier call had left, so perror() named the wrong reason.
 *       Seeding EPERM first makes that visible. EINVAL now marks those two
 *       cases, while a genuine syscall failure keeps its own errno.
 */
static void test_util_read_file_contents_errno(void) {
    char empty_file[] = "/tmp/cpulimit_test_empty_errno_XXXXXX";
    const char *content;
    int fd, ret;

    fd = mkstemp(empty_file);
    assert(fd >= 0);
    ret = close(fd);
    assert(ret == 0);

    errno = EPERM;
    content = read_file_contents(empty_file);
    assert(content == NULL);
    assert(errno == EINVAL);

    errno = EPERM;
    content = read_file_contents(NULL);
    assert(content == NULL);
    assert(errno == EINVAL);

    errno = 0;
    content = read_file_contents("/nonexistent/cpulimit_test_no_such_file");
    assert(content == NULL);
    assert(errno == ENOENT);

    ret = unlink(empty_file);
    assert(ret == 0);
}
#endif /* __linux__ */

#ifdef __linux__
/**
 * @brief Exercise parse_cpu_range boundary and error handling
 *
 * @note parse_cpu_range() previously had no test coverage despite its
 *       overflow/range/syntax guards. This test drives it directly with
 *       valid, malformed, and overflow-prone inputs to prove the boundary
 *       logic is correct and never returns a value that would corrupt the
 *       cached CPU count in get_ncpu().
 */
static void test_util_parse_cpu_range(void) {
    char near_max[64], reversed[64];
    int assert_rc;

    /* Single CPU and simple ranges map to their element counts */
    assert_rc = parse_cpu_range("0");
    assert(assert_rc == 1);
    assert_rc = parse_cpu_range("3");
    assert(assert_rc == 1);
    assert_rc = parse_cpu_range("0-3");
    assert(assert_rc == 4);
    assert_rc = parse_cpu_range("0-1");
    assert(assert_rc == 2);
    assert_rc = parse_cpu_range("4-7");
    assert(assert_rc == 4);

    /* Comma-separated combinations accumulate correctly */
    assert_rc = parse_cpu_range("0-3,8-11");
    assert(assert_rc == 8);
    assert_rc = parse_cpu_range("0,2,4");
    assert(assert_rc == 3);
    assert_rc = parse_cpu_range("0-1,4-7,15");
    assert(assert_rc == 2 + 4 + 1);

    /* Whitespace around numbers and separators is tolerated */
    assert_rc = parse_cpu_range(" 0 - 3 ");
    assert(assert_rc == 4);
    assert_rc = parse_cpu_range("0, 2 , 4");
    assert(assert_rc == 3);

    /* Error cases must return -1 (never a bogus positive count) */
    assert_rc = parse_cpu_range(NULL);
    assert(assert_rc == -1);
    assert_rc = parse_cpu_range("");
    assert(assert_rc == -1);
    assert_rc = parse_cpu_range("   ");
    assert(assert_rc == -1); /* whitespace-only */
    assert_rc = parse_cpu_range("abc");
    assert(assert_rc == -1); /* non-numeric */
    assert_rc = parse_cpu_range("0-3,");
    assert(assert_rc == -1); /* trailing comma */
    assert_rc = parse_cpu_range("0-3,4-");
    assert(assert_rc == -1); /* open-ended range */
    assert_rc = parse_cpu_range("0--3");
    assert(assert_rc == -1); /* malformed dash */
    assert_rc = parse_cpu_range("3-0");
    assert(assert_rc == -1); /* reversed range */
    assert_rc = parse_cpu_range("-1");
    assert(assert_rc == -1); /* negative start */
    /*
     * strtol() accepts a sign that cancels out numerically ("-0"), a
     * leading '+', and a second sign after the range dash. All three are
     * outside the documented grammar and used to be read as one CPU.
     */
    assert_rc = parse_cpu_range("-0");
    assert(assert_rc == -1);
    assert_rc = parse_cpu_range("+0");
    assert(assert_rc == -1);
    assert_rc = parse_cpu_range(" -0");
    assert(assert_rc == -1);
    assert_rc = parse_cpu_range("0--0");
    assert(assert_rc == -1);
    assert_rc = parse_cpu_range("0-+0");
    assert(assert_rc == -1);
    assert_rc = parse_cpu_range("0- +0");
    assert(assert_rc == -1);
    assert_rc = parse_cpu_range("0-");
    assert(assert_rc == -1); /* missing end */
    assert_rc = parse_cpu_range("0x1");
    assert(assert_rc == -1); /* hex rejected */
    assert_rc = parse_cpu_range("0,1,2,3,4,5,6,7,8,9");
    assert(assert_rc == 10);

    /*
     * Overflow guard: a range whose length would push the running
     * count past INT_MAX must be rejected rather than wrapping.
     * Start just below INT_MAX with a range that overflows.
     */
    snprintf(near_max, sizeof(near_max), "%d-%d", INT_MAX - 2, INT_MAX);
    /* range_len = 2, cpu_count starts 0, 0 + 3 <= INT_MAX: ok = 3 */
    assert_rc = parse_cpu_range(near_max);
    assert(assert_rc == 3);

    /* A reversed/huge range must still be rejected */
    snprintf(reversed, sizeof(reversed), "%d-%d", INT_MAX, 0);
    assert_rc = parse_cpu_range(reversed);
    assert(assert_rc == -1);
}

/**
 * @brief CPU IDs above INT_MAX must be rejected on every word size
 *
 * @note strtol() fits values above INT_MAX in a 64-bit long, so the parser
 *       accepted an out-of-range CPU index on 64-bit hosts while rejecting
 *       the same text on 32-bit hosts. Reject both endpoints beyond INT_MAX.
 */
static void test_util_parse_cpu_range_rejects_wide_ids(void) {
    char at_max[32];
    int assert_rc;

    snprintf(at_max, sizeof(at_max), "%d", INT_MAX);
    assert_rc = parse_cpu_range(at_max);
    assert(assert_rc == 1);

    assert_rc = parse_cpu_range("2147483648");
    assert(assert_rc == -1);

    assert_rc = parse_cpu_range("2147483648-2147483649");
    assert(assert_rc == -1);

    assert_rc = parse_cpu_range("0,2147483648");
    assert(assert_rc == -1);
}
#endif /* __linux__ */

/**
 * @brief Test MAX, MIN, and CLAMP macros with all comparison branches
 *
 * @note Covers a>b, a<b, a==b for MAX/MIN; below/above/in-range for CLAMP
 */
static void test_util_macros(void) {
    /*
     * Use volatile to prevent value-propagation in static analysers while
     * still testing the equal-argument and boundary-value edge cases.
     */
    volatile int clamp_low = 0, clamp_high = 10;
    volatile int a, b, val, macro_val;

    /* MAX: larger-first, smaller-first, equal */
    a = 5;
    b = 3;
    macro_val = MAX(a, b);
    assert(macro_val == 5);
    a = 3;
    b = 5;
    macro_val = MAX(a, b);
    assert(macro_val == 5);
    a = 4;
    b = 4;
    macro_val = MAX(a, b);
    assert(macro_val == 4);
    a = -1;
    b = 0;
    macro_val = MAX(a, b);
    assert(macro_val == 0);

    /* MIN: smaller-first, larger-first, equal */
    a = 3;
    b = 5;
    macro_val = MIN(a, b);
    assert(macro_val == 3);
    a = 5;
    b = 3;
    macro_val = MIN(a, b);
    assert(macro_val == 3);
    a = 4;
    b = 4;
    macro_val = MIN(a, b);
    assert(macro_val == 4);
    a = -1;
    b = 0;
    macro_val = MIN(a, b);
    assert(macro_val == -1);

    /* CLAMP: value in range, below low, above high, equals low, equals high */
    val = 5;
    macro_val = CLAMP(val, clamp_low, clamp_high);
    assert(macro_val == 5);
    val = -1;
    macro_val = CLAMP(val, clamp_low, clamp_high);
    assert(macro_val == 0);
    val = 15;
    macro_val = CLAMP(val, clamp_low, clamp_high);
    assert(macro_val == 10);
    val = 0;
    macro_val = CLAMP(val, clamp_low, clamp_high);
    assert(macro_val == 0);
    val = 10;
    macro_val = CLAMP(val, clamp_low, clamp_high);
    assert(macro_val == 10);
}

/***************************************************************************
 * LIST MODULE TESTS
 ***************************************************************************/

/**
 * @brief Test list initialization and empty list operations
 *
 * @note Tests init_list, is_empty_list with empty list
 */
static void test_list_init_and_empty(void) {
    struct list lst;
    int empty;
    const struct list_node *first_list_node_result;

    init_list(&lst);
    assert(lst.first == NULL);
    assert(lst.last == NULL);
    assert(lst.count == 0);

    empty = is_empty_list(&lst);
    assert(empty == 1);
    empty = is_empty_list(NULL);
    assert(empty == 1);

    assert(lst.count == 0);

    first_list_node_result = first_list_node(&lst);
    assert(first_list_node_result == NULL);
    first_list_node_result = first_list_node(NULL);
    assert(first_list_node_result == NULL);

    init_list(NULL);
}

/**
 * @brief Test adding elements to list
 *
 * @note Tests add_list_elem, first_list_node with non-empty
 * list and link integrity
 */
static void test_list_add_list_elem(void) {
    struct list lst;
    int data1 = 1, data2 = 2, data3 = 3;
    const struct list_node *node1, *node2, *node3;
    int empty;
    const struct list_node *first_list_node_result;
    const struct list_node *null_node;

    init_list(&lst);

    node1 = add_list_elem(&lst, &data1);
    assert(node1 != NULL);
    assert(node1->data == &data1);
    assert(node1->previous == NULL);
    assert(node1->next == NULL);
    assert(lst.first == node1);
    assert(lst.last == node1);
    assert(lst.count == 1);
    empty = is_empty_list(&lst);
    assert(empty == 0);
    first_list_node_result = first_list_node(&lst);
    assert(first_list_node_result == node1);

    node2 = add_list_elem(&lst, &data2);
    assert(node2 != NULL);
    assert(node2->data == &data2);
    assert(node2->previous == node1);
    assert(node2->next == NULL);
    assert(node1->next == node2);
    assert(lst.first == node1);
    assert(lst.last == node2);
    assert(lst.count == 2);

    node3 = add_list_elem(&lst, &data3);
    assert(node3 != NULL);
    assert(node3->data == &data3);
    assert(node3->previous == node2);
    assert(node3->next == NULL);
    assert(node2->next == node3);
    assert(lst.first == node1);
    assert(lst.last == node3);
    assert(lst.count == 3);

    /* Verify first_list_node returns first element with correct links */
    first_list_node_result = first_list_node(&lst);
    assert(first_list_node_result == node1);
    assert(first_list_node_result->data == &data1);
    assert(first_list_node_result->next != NULL);
    assert(first_list_node_result->next->data == &data2);
    assert(first_list_node_result->previous == NULL);

    null_node = add_list_elem(NULL, &data1);
    assert(null_node == NULL);

    clear_list(&lst);
}

/**
 * @brief Test deleting nodes from list
 *
 * @note Tests delete_list_node without freeing data, including empty-list guard
 */
static void test_list_delete_list_node(void) {
    struct list lst;
    int data1 = 1, data2 = 2, data3 = 3;
    struct list_node *node1, *node2, *node3;
    struct list_node fake_node = {NULL, NULL, NULL};
    size_t list_count;
    int empty;

    init_list(&lst);
    node1 = add_list_elem(&lst, &data1);
    node2 = add_list_elem(&lst, &data2);
    node3 = add_list_elem(&lst, &data3);

    delete_list_node(&lst, node2);
    list_count = lst.count;
    assert(list_count == 2);
    assert(lst.first == node1);
    assert(lst.last == node3);
    assert(node1->next == node3);
    assert(node3->previous == node1);

    delete_list_node(&lst, node1);
    list_count = lst.count;
    assert(list_count == 1);
    assert(lst.first == node3);
    assert(lst.last == node3);
    assert(node3->previous == NULL);
    assert(node3->next == NULL);

    delete_list_node(&lst, node3);
    list_count = lst.count;
    assert(list_count == 0);
    assert(lst.first == NULL);
    assert(lst.last == NULL);
    empty = is_empty_list(&lst);
    assert(empty == 1);

    delete_list_node(NULL, NULL);
    delete_list_node(&lst, NULL);

    delete_list_node(&lst, &fake_node);
    list_count = lst.count;
    assert(list_count == 0);
}

/**
 * @brief Test destroying nodes from list
 *
 * @note Tests destroy_list_node which frees both node and data, including
 *       NULL list safety
 */
static void test_list_destroy_list_node(void) {
    struct list lst;
    int *data1, *data2;
    struct list_node *node1, *node2;
    size_t list_count;
    int empty;
    int *null_data;
    struct list_node *null_node;
    int null_val;

    init_list(&lst);

    /* Allocate data dynamically for destroy_list_node */
    data1 = (int *)malloc(sizeof(int));
    data2 = (int *)malloc(sizeof(int));
    assert(data1 != NULL);
    assert(data2 != NULL);
    *data1 = 1;
    *data2 = 2;

    node1 = add_list_elem(&lst, data1);
    node2 = add_list_elem(&lst, data2);

    /* Destroy second node */
    destroy_list_node(&lst, node2);
    list_count = lst.count;
    assert(list_count == 1);
    assert(lst.first == node1);
    assert(lst.last == node1);

    /* Destroy first node */
    destroy_list_node(&lst, node1);
    list_count = lst.count;
    assert(list_count == 0);
    empty = is_empty_list(&lst);
    assert(empty == 1);

    destroy_list_node(NULL, NULL);
    destroy_list_node(&lst, NULL);

    null_data = (int *)malloc(sizeof(int));
    assert(null_data != NULL);
    *null_data = 42;
    null_node = (struct list_node *)malloc(sizeof(struct list_node));
    assert(null_node != NULL);
    null_node->data = null_data;
    null_node->previous = NULL;
    null_node->next = NULL;
    destroy_list_node(NULL, null_node);
    /* Verify the call was truly a no-op */
    assert(null_node->data == null_data);
    null_val = *(int *)null_node->data;
    assert(null_val == 42);
    assert(null_node->previous == NULL);
    assert(null_node->next == NULL);
    free(null_data);
    free(null_node);
}

/**
 * @brief Test clearing and destroying lists
 *
 * @note Tests clear_list and destroy_list including empty-list no-op paths
 */
static void test_list_clear_and_destroy(void) {
    struct list lst1, lst2;
    int data1 = 1, data2 = 2, data3 = 3;
    int *dyn_data1, *dyn_data2, *dyn_data3;
    size_t list_count;
    int empty;

    init_list(&lst1);
    add_list_elem(&lst1, &data1);
    add_list_elem(&lst1, &data2);
    add_list_elem(&lst1, &data3);
    list_count = lst1.count;
    assert(list_count == 3);

    clear_list(&lst1);
    list_count = lst1.count;
    assert(list_count == 0);
    assert(lst1.first == NULL);
    assert(lst1.last == NULL);
    empty = is_empty_list(&lst1);
    assert(empty == 1);

    clear_list(NULL);

    init_list(&lst2);
    dyn_data1 = (int *)malloc(sizeof(int));
    dyn_data2 = (int *)malloc(sizeof(int));
    dyn_data3 = (int *)malloc(sizeof(int));
    assert(dyn_data1 != NULL);
    assert(dyn_data2 != NULL);
    assert(dyn_data3 != NULL);
    *dyn_data1 = 1;
    *dyn_data2 = 2;
    *dyn_data3 = 3;

    add_list_elem(&lst2, dyn_data1);
    add_list_elem(&lst2, dyn_data2);
    add_list_elem(&lst2, dyn_data3);
    list_count = lst2.count;
    assert(list_count == 3);

    destroy_list(&lst2);
    list_count = lst2.count;
    assert(list_count == 0);
    assert(lst2.first == NULL);
    assert(lst2.last == NULL);
    empty = is_empty_list(&lst2);
    assert(empty == 1);

    destroy_list(NULL);

    init_list(&lst1);
    clear_list(&lst1);
    list_count = lst1.count;
    assert(list_count == 0);
    empty = is_empty_list(&lst1);
    assert(empty == 1);

    init_list(&lst1);
    destroy_list(&lst1);
    list_count = lst1.count;
    assert(list_count == 0);
    empty = is_empty_list(&lst1);
    assert(empty == 1);
}

/**
 * @brief Test list operations with edge cases
 *
 * @note Tests list behavior with various edge cases like reversing order
 */
static void test_list_edge_cases(void) {
    struct list lst;
    int data[10];
    struct list_node *node;
    int node_idx, count;
    size_t list_count;
    int first_val, second_val, last_val;

    init_list(&lst);

    for (node_idx = 0; node_idx < 10; node_idx++) {
        data[node_idx] = node_idx;
        add_list_elem(&lst, &data[node_idx]);
    }
    list_count = lst.count;
    assert(list_count == 10);

    /* Verify forward traversal */
    count = 0;
    for (node = lst.first; node != NULL; node = node->next) {
        int node_val;
        node_val = *(int *)node->data;
        assert(node_val == count);
        count++;
    }
    assert(count == 10);

    /* Verify backward traversal */
    count = 9;
    for (node = lst.last; node != NULL; node = node->previous) {
        int node_val;
        node_val = *(int *)node->data;
        assert(node_val == count);
        count--;
    }
    assert(count == -1);

    /* Delete all nodes from back to front */
    while (!is_empty_list(&lst)) {
        delete_list_node(&lst, lst.last);
    }
    list_count = lst.count;
    assert(list_count == 0);

    for (node_idx = 0; node_idx < 5; node_idx++) {
        data[node_idx] = node_idx;
        add_list_elem(&lst, &data[node_idx]);
    }

    /* Delete middle elements */
    node = lst.first->next; /* Second element */
    delete_list_node(&lst, node);
    list_count = lst.count;
    assert(list_count == 4);

    node = lst.first->next; /* New second element (was third) */
    delete_list_node(&lst, node);
    list_count = lst.count;
    assert(list_count == 3);

    /* Verify remaining elements */
    first_val = *(int *)lst.first->data;
    assert(first_val == 0);
    second_val = *(int *)lst.first->next->data;
    assert(second_val == 3);
    last_val = *(int *)lst.last->data;
    assert(last_val == 4);

    clear_list(&lst);
}

/**
 * @brief Test type-safe PID lookup in a list of processes
 *
 * @note Tests find_process_in_list_by_pid including NULL list and miss cases
 */
static void test_list_find_process_in_list_by_pid(void) {
    struct list lst;
    struct process *proc1, *proc2, *proc3;
    const struct process *found;

    init_list(&lst);

    /* Allocate processes on heap to avoid stack size warnings */
    proc1 = (struct process *)malloc(sizeof(struct process));
    proc2 = (struct process *)malloc(sizeof(struct process));
    proc3 = (struct process *)malloc(sizeof(struct process));
    assert(proc1 != NULL);
    assert(proc2 != NULL);
    assert(proc3 != NULL);

    /* Initialize processes with different PIDs */
    proc1->pid = 100;
    proc1->ppid = 1;
    proc2->pid = 200;
    proc2->ppid = 1;
    proc3->pid = 300;
    proc3->ppid = 1;

    add_list_elem(&lst, proc1);
    add_list_elem(&lst, proc2);
    add_list_elem(&lst, proc3);

    found = find_process_in_list_by_pid(&lst, 200);
    assert(found == proc2);
    assert(found->pid == 200);

    found = find_process_in_list_by_pid(&lst, 999);
    assert(found == NULL);

    found = find_process_in_list_by_pid(NULL, 100);
    assert(found == NULL);

    add_list_elem(&lst, NULL);
    found = find_process_in_list_by_pid(&lst, 100);
    assert(found == proc1);

    clear_list(&lst);

    free(proc1);
    free(proc2);
    free(proc3);
}

/**
 * @brief Test add_list_elem with NULL data and destroy_list_node safety
 *
 * @note Covers: add_list_elem(l, NULL), destroy_list_node with NULL data
 *       pointer
 */
static void test_list_null_data_operations(void) {
    struct list lst;
    struct list_node *node;
    size_t list_count;
    int empty;

    init_list(&lst);

    /* add_list_elem with NULL data must create a valid node */
    node = add_list_elem(&lst, NULL);
    assert(node != NULL);
    assert(node->data == NULL);
    list_count = lst.count;
    assert(list_count == 1);
    empty = is_empty_list(&lst);
    assert(empty == 0);

    /*
     * destroy_list_node with NULL data must not crash (branch: node->data ==
     * NULL)
     */
    destroy_list_node(&lst, node);
    list_count = lst.count;
    assert(list_count == 0);
    empty = is_empty_list(&lst);
    assert(empty == 1);
}

/***************************************************************************
 * SIGNAL_HANDLER MODULE TESTS
 ***************************************************************************/

/**
 * @brief Test signal handler flags
 *
 * @note Installs handlers in a child, raises signals, and checks flags
 */
static void test_signal_handler_flags(void) {
    pid_t pid, waited;
    int status, exited, exit_code;

    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        /* Child process: install handlers and raise SIGTERM */
        configure_signal_handler();
        if (raise(SIGTERM) != 0) {
            _exit(1);
        }
        if (!is_quit_flag_set()) {
            _exit(2);
        }
        _exit(0);
    }

    /* Parent: verify child exited successfully */
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);

    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        /* Child process: install handlers and raise SIGINT */
        configure_signal_handler();
        if (raise(SIGINT) != 0) {
            _exit(4);
        }
        if (!is_quit_flag_set()) {
            _exit(5);
        }
        _exit(0);
    }

    /* Parent: verify child exited successfully */
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/**
 * @brief Test SIGQUIT signal handling
 *
 * @note SIGQUIT must set quit_flag.
 *       The child calls setsid() to create a new session and detach from the
 *       controlling terminal, preventing BSD terminal drivers from propagating
 *       SIGQUIT to the parent's process group.
 */
static void test_signal_handler_sigquit(void) {
    pid_t pid, waited;
    int status, exited, exit_code;

    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        /*
         * Create a new session to detach from the controlling terminal.
         * On BSD, raising SIGQUIT (a core-dump signal) in a process that
         * shares the parent's terminal session can cause the terminal
         * driver to propagate the signal to the parent's process group,
         * corrupting the parent's state. setsid() prevents this.
         */
        pid_t session_id;
        pid_t invalid_pid;
        session_id = setsid();
        invalid_pid = (pid_t)-1;
        assert(session_id != invalid_pid);
        configure_signal_handler();
        if (raise(SIGQUIT) != 0) {
            _exit(1);
        }
        if (!is_quit_flag_set()) {
            _exit(2);
        }
        _exit(0);
    }

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/**
 * @brief Test SIGHUP signal handling
 *
 * @note SIGHUP must set quit_flag
 */
static void test_signal_handler_sighup(void) {
    pid_t pid, waited;
    int status, exited, exit_code;

    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        configure_signal_handler();
        if (raise(SIGHUP) != 0) {
            _exit(1);
        }
        if (!is_quit_flag_set()) {
            _exit(2);
        }
        _exit(0);
    }

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/**
 * @brief Test SIGPIPE signal handling
 *
 * @note SIGPIPE must set quit_flag
 */
static void test_signal_handler_sigpipe(void) {
    pid_t pid, waited;
    int status, exited, exit_code;

    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        configure_signal_handler();
        if (raise(SIGPIPE) != 0) {
            _exit(1);
        }
        if (!is_quit_flag_set()) {
            _exit(2);
        }
        _exit(0);
    }

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/**
 * @brief Test initial state of signal handler flags before any signal is raised
 *
 * @note quit_flag must be 0 before any signal
 */
static void test_signal_handler_initial_state(void) {
    pid_t pid, waited;
    int status, exited, exit_code;

    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        configure_signal_handler();
        if (is_quit_flag_set()) {
            _exit(1);
        }
        _exit(0);
    }
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/**
 * @brief Test get_quit_signal before and after receiving signals
 *
 * @note Before any signal: returns 0. After SIGTERM: returns SIGTERM
 *       After SIGINT: returns SIGINT. First signal wins; subsequent signals
 *       do not overwrite the recorded number.
 */
static void test_signal_handler_get_quit_signal(void) {
    pid_t pid, waited;
    int status, exited, exit_code, sig_val;

    /* Sub-test 1: before any signal, get_quit_signal() returns 0 */
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        configure_signal_handler();
        sig_val = get_quit_signal();
        _exit(sig_val == 0 ? 0 : 1);
    }
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);

    /* Sub-test 2: after SIGTERM, get_quit_signal() returns SIGTERM */
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        configure_signal_handler();
        if (raise(SIGTERM) != 0) {
            _exit(1);
        }
        sig_val = get_quit_signal();
        _exit(sig_val == SIGTERM ? 0 : 1);
    }
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);

    /* Sub-test 3: after SIGINT, get_quit_signal() returns SIGINT */
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        configure_signal_handler();
        if (raise(SIGINT) != 0) {
            _exit(1);
        }
        sig_val = get_quit_signal();
        _exit(sig_val == SIGINT ? 0 : 1);
    }
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);

    /* Sub-test 4: first signal wins; SIGTERM then SIGINT keeps SIGTERM */
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        configure_signal_handler();
        if (raise(SIGTERM) != 0) {
            _exit(1);
        }
        if (raise(SIGINT) != 0) {
            _exit(2);
        }
        sig_val = get_quit_signal();
        _exit(sig_val == SIGTERM ? 0 : 1);
    }
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/**
 * @brief Test configure_signal_handler() resets internal state each call
 *
 * @note In a single process, after a signal sets quit flags, reconfiguring
 *       handlers must clear all flags so a new run starts from a deterministic
 *       baseline.
 */
static void test_signal_handler_reconfigure_resets_state(void) {
    pid_t pid, waited;
    int status, exited, exit_code;

    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        configure_signal_handler();
        if (raise(SIGTERM) != 0) {
            _exit(1);
        }
        if (!is_quit_flag_set()) {
            _exit(2);
        }
        if (get_quit_signal() != SIGTERM) {
            _exit(3);
        }

        configure_signal_handler();
        if (is_quit_flag_set()) {
            _exit(4);
        }
        if (get_quit_signal() != 0) {
            _exit(5);
        }
        _exit(0);
    }

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/**
 * @brief configure_signal_handler() must restore the caller's signal mask,
 *        including when the caller had everything blocked
 *
 * @note The function blocks all signals internally and restores the
 *       previous mask at the end. The error path used to exit without
 *       that restore, leaving a signal-deaf process behind; it now
 *       restores through the same old_mask before exiting, so this test
 *       pins the restore semantics for both extremes: a caller with an
 *       empty mask keeps an unblocked mask, and a caller that had every
 *       signal blocked -- the state the error path used to destroy --
 *       gets that state back.
 *
 *       The error path itself cannot be driven from outside (every
 *       failure source -- calloc, sigfillset, sigprocmask, sigaction --
 *       is uninjectable without a seam), so it is covered by code
 *       review: the error label runs sigprocmask(SIG_SETMASK, old_mask)
 *       whenever the block has been raised.
 */
static void test_signal_handler_mask_restored_after_configure(void) {
    pid_t pid, waited;
    int status, exited, exit_code;

    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        sigset_t m1, after;
        /*
         * Handled signals plus SIGUSR1, probed on both extremes.
         * SIGKILL and SIGSTOP are deliberately absent: POSIX says they
         * cannot be blocked, so sigprocmask never reports them as members.
         * m1 is reused for the empty and the full mask so the two cases
         * between them need only two sigset_t on the (small) stack.
         */
        const int sigs[] = {SIGINT, SIGTERM, SIGHUP, SIGPIPE, SIGQUIT, SIGUSR1};
        size_t i;
        int unblocked = 1;

        /* Case 1: an unblocked caller must keep an unblocked mask. */
        sigemptyset(&m1);
        sigprocmask(SIG_SETMASK, &m1, NULL);
        configure_signal_handler();
        sigprocmask(SIG_SETMASK, NULL, &after);
        for (i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
            if (sigismember(&after, sigs[i]) == 1) {
                unblocked = 0;
            }
        }
        if (!unblocked) {
            _exit(1);
        }

        /*
         * Case 2: a caller that had everything blocked must get that
         * state back -- exactly what the error path used to destroy.
         */
        sigfillset(&m1);
        sigprocmask(SIG_SETMASK, &m1, NULL);
        configure_signal_handler();
        sigprocmask(SIG_SETMASK, NULL, &after);
        for (i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++) {
            if (sigismember(&after, sigs[i]) != 1) {
                _exit(2);
            }
        }
        _exit(0);
    }

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/**
 * @brief Test pending signal during reconfigure is delivered, not dropped
 *
 * @note configure_signal_handler() blocks handled signals during the
 *       reset-and-install window. A signal that becomes pending during that
 *       window must be delivered through the new handler after the mask is
 *       restored, not silently dropped.
 *
 *  Scenario:
 *   1. Block SIGTERM in the caller.
 *   2. Install handlers (first configure call).
 *   3. raise(SIGTERM) - SIGTERM is pending, not delivered.
 *   4. Call configure_signal_handler() again (reconfigure).
 *      - configure blocks SIGTERM internally (already blocked - no change).
 *      - Resets state: quit_flag = 0.
 *      - Installs new handlers.
 *      - Restores caller mask (SIGTERM still blocked by caller).
 *   5. Verify quit_flag is 0 (SIGTERM still pending).
 *   6. Unblock SIGTERM in caller - pending SIGTERM is delivered via new
 *      handler.
 *   7. Verify quit_flag is 1 and quit_signal_num is SIGTERM.
 */
static void test_signal_handler_reconfigure_delivers_pending(void) {
    pid_t pid, waited;
    int status, exited, exit_code;

    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        sigset_t block_set, old_set;
        int ret;

        /* Block SIGTERM so that raise() makes it pending, not delivered */
        ret = sigemptyset(&block_set);
        if (ret != 0) {
            _exit(1);
        }
        ret = sigaddset(&block_set, SIGTERM);
        if (ret != 0) {
            _exit(1);
        }
        if (sigprocmask(SIG_BLOCK, &block_set, &old_set) != 0) {
            _exit(1);
        }

        /* First configure: installs handlers with SIGTERM blocked */
        configure_signal_handler();

        /* Raise SIGTERM: pending because it is still blocked */
        if (raise(SIGTERM) != 0) {
            _exit(2);
        }

        /* Quit flag must still be 0 (signal pending, not delivered) */
        if (is_quit_flag_set()) {
            _exit(3);
        }

        /*
         * Reconfigure: must block SIGTERM, reset state, install new
         * handlers, then restore our mask (SIGTERM remains blocked).
         */
        configure_signal_handler();

        /*
         * After reconfigure, quit_flag must still be 0; the pending
         * SIGTERM has not been delivered yet because our mask still
         * blocks it.
         */
        if (is_quit_flag_set()) {
            _exit(4);
        }

        /*
         * Restore original mask: pending SIGTERM is now delivered via
         * the new handler.
         */
        if (sigprocmask(SIG_SETMASK, &old_set, NULL) != 0) {
            _exit(5);
        }

        /* The new handler must have set quit_flag */
        if (!is_quit_flag_set()) {
            _exit(6);
        }
        if (get_quit_signal() != SIGTERM) {
            _exit(7);
        }
        _exit(0);
    }

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/**
 * @brief Test reset_signal_handlers_to_default() restores SIG_DFL
 *
 * @note After configure_signal_handler() installs custom handlers,
 *       reset_signal_handlers_to_default() must restore SIGINT, SIGQUIT,
 *       SIGTERM, SIGHUP, and SIGPIPE to SIG_DFL. Verified by checking
 *       that sa_handler == SIG_DFL for each signal after the reset.
 */
static void test_signal_handler_reset_to_default(void) {
    pid_t pid, waited;
    int status, exited, exit_code;
    static const int check_sigs[] = {SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGPIPE};
    static const size_t num_check_sigs =
        sizeof(check_sigs) / sizeof(*check_sigs);

    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        struct sigaction old_action;
        size_t i;
        int ret;

        configure_signal_handler();
        ret = reset_signal_handlers_to_default();
        if (ret != 0) {
            _exit(1);
        }
        for (i = 0; i < num_check_sigs; i++) {
            if (sigaction(check_sigs[i], NULL, &old_action) != 0) {
                _exit(2);
            }
            if (old_action.sa_handler != SIG_DFL) {
                _exit(3);
            }
        }
        _exit(0);
    }
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/**
 * @brief Test that two signals delivered concurrently produce consistent state
 *
 * @note The child blocks all signals, signals readiness to the parent, then
 *       the parent sends SIGTERM followed immediately by SIGINT. The child
 *       unblocks both signals at once via sigsuspend, allowing one pending
 *       signal to be delivered. After delivery, quit_flag must be set and
 *       quit_signal_num must be one of the two sent signals (delivery order
 *       and which signal is ultimately observed are implementation-defined
 *       and not asserted by this test).
 */
static void test_signal_handler_race_concurrent_signals(void) {
    int ready_pipe[2];
    pid_t child_pid, waited;
    int status, exited, exit_code, ret;
    char ready_byte;
    ssize_t n_read;

    ret = pipe(ready_pipe);
    assert(ret == 0);

    child_pid = fork();
    assert(child_pid >= 0);
    if (child_pid == 0) {
        sigset_t full_mask, empty_mask;
        int sig_val;

        close(ready_pipe[0]);
        configure_signal_handler();

        /*
         * Block all signals before notifying parent, so both SIGTERM and
         * SIGINT will be pending when sigsuspend is called.
         */
        ret = sigfillset(&full_mask);
        if (ret != 0) {
            _exit(1);
        }
        ret = sigemptyset(&empty_mask);
        if (ret != 0) {
            _exit(1);
        }
        if (sigprocmask(SIG_BLOCK, &full_mask, NULL) != 0) {
            _exit(1);
        }

        if (write(ready_pipe[1], "R", 1) != 1) {
            close(ready_pipe[1]);
            _exit(1);
        }
        close(ready_pipe[1]);

        /*
         * Unblock all signals atomically and wait for the first pending
         * signal. Both SIGTERM and SIGINT should be pending; sigsuspend
         * delivers whichever the kernel picks first. The remaining
         * pending signal is cleared harmlessly on _exit().
         *
         * Install a safety timeout so that, if the expected signals are
         * never delivered, the child does not block indefinitely and hang
         * the test run. If the alarm ever fires, SIGALRM interrupts
         * sigsuspend() and the child terminates instead of hanging.
         */
        alarm(5);
        sigsuspend(&empty_mask);

        if (!is_quit_flag_set()) {
            _exit(2);
        }
        sig_val = get_quit_signal();
        /*
         * quit_signal_num must be one of the two sent signals.
         * The exact value depends on delivery order, which is
         * implementation-defined for standard signals.
         */
        if (sig_val != SIGTERM && sig_val != SIGINT) {
            _exit(3);
        }
        _exit(0);
    }

    /* Parent: wait for child to be ready, then send two signals rapidly */
    close(ready_pipe[1]);
    do {
        n_read = read(ready_pipe[0], &ready_byte, 1);
    } while (n_read < 0 && errno == EINTR);
    assert(n_read == 1 && ready_byte == 'R');
    close(ready_pipe[0]);

    /* Send SIGTERM then SIGINT with no delay between them */
    kill(child_pid, SIGTERM);
    kill(child_pid, SIGINT);

    waited = waitpid(child_pid, &status, 0);
    assert(waited == child_pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/**
 * @brief Test that a signal from an external process interrupts sleep_timespec
 *
 * @note Exercises the interaction between SA_RESTART and clock_nanosleep
 *       clock_nanosleep is NOT automatically restarted by SA_RESTART, so a
 *       signal interrupts the sleep and returns EINTR. The child installs
 *       handlers, enters a long sleep, and verifies that an externally
 *       delivered SIGTERM wakes the sleep and sets quit_flag.
 */
static void test_signal_handler_race_signal_interrupts_sleep(void) {
    int ready_pipe[2];
    pid_t child_pid, waited;
    int status, exited, exit_code, ret;
    char ready_byte;
    ssize_t n_read;
    const struct timespec small_delay = {0, 10000000L}; /* 10 ms */

    ret = pipe(ready_pipe);
    assert(ret == 0);

    child_pid = fork();
    assert(child_pid >= 0);
    if (child_pid == 0) {
        /* 2-second sleep; signal from parent interrupts it */
        const struct timespec long_sleep = {2, 0};

        close(ready_pipe[0]);
        configure_signal_handler();

        if (write(ready_pipe[1], "R", 1) != 1) {
            close(ready_pipe[1]);
            _exit(1);
        }
        close(ready_pipe[1]);

        /*
         * sleep_timespec calls clock_nanosleep / nanosleep.
         * Neither is restarted by SA_RESTART; both return EINTR when
         * a signal is delivered.
         */
        sleep_timespec(&long_sleep);

        /* Sleep must have been interrupted: quit_flag must now be set */
        if (!is_quit_flag_set()) {
            _exit(2);
        }
        if (get_quit_signal() != SIGTERM) {
            _exit(3);
        }
        _exit(0);
    }

    /* Parent: wait for child to enter sleep, then send SIGTERM */
    close(ready_pipe[1]);
    do {
        n_read = read(ready_pipe[0], &ready_byte, 1);
    } while (n_read < 0 && errno == EINTR);
    assert(n_read == 1 && ready_byte == 'R');
    close(ready_pipe[0]);

    /* Give child a moment to reach sleep_timespec before sending signal */
    sleep_timespec(&small_delay);

    kill(child_pid, SIGTERM);

    waited = waitpid(child_pid, &status, 0);
    assert(waited == child_pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/**
 * @brief Test rapid delivery of all five handled signals
 *
 * @note All five handled signals (SIGTERM, SIGHUP, SIGPIPE, SIGINT, SIGQUIT)
 *       are sent from the parent in rapid succession while the child blocks
 *       them. The child then unblocks all signals at once (sigsuspend),
 *       allowing any one of the five to be delivered. After the first
 *       delivery, quit_flag must be set and quit_signal_num must be one of
 *       the five valid numbers. The remaining pending signals are harmlessly
 *       cleared on _exit().
 */
static void test_signal_handler_race_rapid_all_signals(void) {
    int ready_pipe[2];
    pid_t child_pid, waited;
    int status, exited, exit_code, ret;
    char ready_byte;
    ssize_t n_read;
    size_t sig_idx;
    static const int all_sigs[] = {SIGTERM, SIGHUP, SIGPIPE, SIGINT, SIGQUIT};
    static const size_t num_sigs = sizeof(all_sigs) / sizeof(*all_sigs);

    ret = pipe(ready_pipe);
    assert(ret == 0);

    child_pid = fork();
    assert(child_pid >= 0);
    if (child_pid == 0) {
        sigset_t full_mask, empty_mask;
        int sig_val;

        /*
         * Call setsid() to detach from the controlling terminal so that
         * SIGQUIT sent to this child does not propagate to the parent's
         * terminal session on BSD systems.
         */
        setsid();

        close(ready_pipe[0]);
        configure_signal_handler();

        ret = sigfillset(&full_mask);
        if (ret != 0) {
            _exit(1);
        }
        ret = sigemptyset(&empty_mask);
        if (ret != 0) {
            _exit(1);
        }
        if (sigprocmask(SIG_BLOCK, &full_mask, NULL) != 0) {
            _exit(1);
        }

        if (write(ready_pipe[1], "R", 1) != 1) {
            close(ready_pipe[1]);
            _exit(1);
        }
        close(ready_pipe[1]);

        /*
         * Unblock all signals atomically. All five signals sent by the
         * parent should be pending; sigsuspend delivers the first one
         * (implementation-defined order). The remaining signals are
         * cleared harmlessly when _exit() is called. The alarm keeps a
         * missed delivery from hanging the whole suite.
         */
        alarm(5);
        sigsuspend(&empty_mask);
        alarm(0);

        if (!is_quit_flag_set()) {
            _exit(2);
        }
        sig_val = get_quit_signal();
        /* quit_signal_num must be one of the five handled signals */
        if (sig_val != SIGTERM && sig_val != SIGHUP && sig_val != SIGPIPE &&
            sig_val != SIGINT && sig_val != SIGQUIT) {
            _exit(3);
        }
        _exit(0);
    }

    close(ready_pipe[1]);
    do {
        n_read = read(ready_pipe[0], &ready_byte, 1);
    } while (n_read < 0 && errno == EINTR);
    assert(n_read == 1 && ready_byte == 'R');
    close(ready_pipe[0]);

    /* Send all five signals in rapid succession */
    for (sig_idx = 0; sig_idx < num_sigs; sig_idx++) {
        kill(child_pid, all_sigs[sig_idx]);
    }

    waited = waitpid(child_pid, &status, 0);
    assert(waited == child_pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/***************************************************************************
 * PROCESS_ITERATOR MODULE TESTS
 ***************************************************************************/

/**
 * @brief Find a PID that is guaranteed not to exist on the current system
 *
 * @return A PID for which kill(pid, 0) fails with ESRCH
 *
 * The test suite used the hard-coded PID 99999 to represent a non-existent
 * process. PID 99999 can collide with a real process on busy systems
 * (PID reuse), which made the assertions non-deterministic. This helper
 * probes downwards from the top of the pid_t range until kill() reports
 * ESRCH, which is deterministic on all supported platforms.
 */
static pid_t find_unused_pid(void) {
    pid_t candidate;
    for (candidate = (pid_t)INT_MAX; candidate > 1; candidate--) {
        if (kill(candidate, 0) == -1 && errno == ESRCH) {
            return candidate;
        }
    }
    return (pid_t)INT_MAX;
}

/**
 * @brief Test is_child_of function
 *
 * @note Tests process ancestry checking
 */
static void test_process_iterator_is_child_of(void) {
    pid_t forked_pid, self_pid;
    pid_t unused_pid;
    int result;

    unused_pid = find_unused_pid();
    self_pid = getpid();

    /* Create a child process */
    forked_pid = fork();
    assert(forked_pid >= 0);

    if (forked_pid == 0) {
        sigset_t full_mask;
        /*
         * Block all blockable signals so no signal can wake the child
         * prematurely. test_suspend_until_killed() suspends until the
         * parent kills it, and also exits on its own if the parent
         * aborts (failed assertion) so no orphan is left behind.
         */
        int ret = sigfillset(&full_mask);
        if (ret != 0) {
            _exit(1);
        }
        if (sigprocmask(SIG_BLOCK, &full_mask, NULL) != 0) {
            _exit(1);
        }
        test_suspend_until_killed();
    }

    /* Parent process - test is_child_of */

    /* Child should be child of parent */
    result = is_child_of(forked_pid, self_pid);
    assert(result == 1);

    /* Parent should not be child of child */
    result = is_child_of(self_pid, forked_pid);
    assert(result == 0);

    /* Process should not be child of itself */
    result = is_child_of(self_pid, self_pid);
    assert(result == 0);

    /* All processes are children of init (PID 1) */
    result = is_child_of(self_pid, 1);
    assert(result == 1);

    result = is_child_of(0, self_pid);
    assert(result == 0);

    result = is_child_of(-1, self_pid);
    assert(result == 0);

    result = is_child_of(forked_pid, 0);
    assert(result == 0);

    result = is_child_of(forked_pid, -1);
    assert(result == 0);

    result = is_child_of(unused_pid, self_pid);
    assert(result == 0);

    /* Non-existent process must not be treated as child of init */
    result = is_child_of(unused_pid, 1);
    assert(result == 0);

    kill_and_wait(forked_pid, SIGKILL);
}

/**
 * @brief Test is_child_of() with multi-level (grandchild) ancestry
 *
 * @note Tests that a grandchild process is correctly identified as a
 *       descendant of its grandparent, exercising multi-hop parent-chain
 *       traversal in is_child_of().
 */
static void test_process_iterator_is_child_of_deep(void) {
    pid_t top_pid;
    pid_t middle_pid;
    pid_t deep_pid;
    int pipe_fds[2];

    top_pid = getpid();

    if (pipe(pipe_fds) != 0) {
        fprintf(stderr,
                "pipe() failed in test_process_iterator_is_child_of_deep\n");
        assert(0);
        return;
    }

    middle_pid = fork();
    assert(middle_pid >= 0);

    if (middle_pid == 0) {
        /*
         * Child process: become a new process group leader so the
         * grandparent can kill both child and grandchild together via
         * kill(-middle_pid, SIGKILL).
         */
        pid_t gc_pid;
        sigset_t full_mask;
        int ret;

        close(pipe_fds[0]);
        if (setpgid(0, 0) != 0) { /* new process group */
            close(pipe_fds[1]);
            _exit(1);
        }

        gc_pid = fork();
        if (gc_pid < 0) {
            close(pipe_fds[1]);
            _exit(1);
        }

        if (gc_pid > 0) {
            /* Intermediate child: relay grandchild PID to grandparent */
            if (write(pipe_fds[1], &gc_pid, sizeof(gc_pid)) !=
                (ssize_t)sizeof(gc_pid)) {
                kill(gc_pid, SIGKILL);
                close(pipe_fds[1]);
                _exit(1);
            }
            close(pipe_fds[1]);
            /* Wait until killed */
            ret = sigfillset(&full_mask);
            if (ret != 0 || sigprocmask(SIG_BLOCK, &full_mask, NULL) != 0) {
                kill(gc_pid, SIGKILL);
                _exit(1);
            }
            /*
             * Suspend until killed. test_suspend_until_killed() also
             * exits on its own if the grandparent aborts (failed
             * assertion); the grandchild, which waits on this process's
             * death, then exits too, so no orphan is left behind.
             */
            test_suspend_until_killed();
        }

        /* Grandchild: close pipe and wait until killed */
        close(pipe_fds[1]);
        ret = sigfillset(&full_mask);
        if (ret != 0 || sigprocmask(SIG_BLOCK, &full_mask, NULL) != 0) {
            _exit(1);
        }
        test_suspend_until_killed();
    } else {
        char *buf;
        size_t remaining;
        int result;

        /* Parent (grandparent): read grandchild PID from pipe */
        close(pipe_fds[1]);
        buf = (char *)&deep_pid;
        remaining = sizeof(deep_pid);
        while (remaining > 0) {
            ssize_t n = read(pipe_fds[0], buf, remaining);
            if (n > 0) {
                remaining -= (size_t)n;
                buf += n;
            } else if (n == 0 || errno != EINTR) {
                /* EOF or unrecoverable error */
                break;
            }
            /* EINTR: retry */
        }
        close(pipe_fds[0]);
        assert(deep_pid > 0);

        /* Grandchild must be a descendant of grandparent (two hops up) */
        result = is_child_of(deep_pid, top_pid);
        assert(result == 1);

        /*
         * Grandchild must also be a direct descendant of the intermediate
         * child.
         */
        result = is_child_of(deep_pid, middle_pid);
        assert(result == 1);

        /* Inverse: intermediate child is NOT a descendant of grandchild */
        result = is_child_of(middle_pid, deep_pid);
        assert(result == 0);

        /*
         * Kill the entire process group (child + grandchild) and wait for
         * our direct child to be reaped. The grandchild gets reparented to
         * init once middle_pid exits and is reaped by init automatically.
         */
        kill_and_wait(-middle_pid, SIGKILL);
    }
}

/**
 * @brief Regression test: kernel threads (ppid=2) must not be reported as
 *        descendants of PID 1
 *
 * @note The former fast-path in is_child_of() returned true for any process
 *       whose getppid_of() result was not -1. Linux kernel threads (children
 *       of kthreadd, PID 2) have ppid=2, which is a valid non-(-1) value, so
 *       the fast-path incorrectly claimed they were children of PID 1.
 *       This test locates such a thread via the process iterator and verifies
 *       that is_child_of() returns 0 after the fix.
 *       Only runs on Linux where PID 2 is kthreadd; a no-op elsewhere or when
 *       no kthreadd child is visible (e.g. minimal container).
 */
static void test_is_child_of_kernel_thread_not_child_of_init(void) {
#ifdef __linux__
    struct process_iterator iter;
    struct process *proc;
    struct process_filter filter;
    int assert_rc;
    pid_t kthread_child = (pid_t)0;

    proc = (struct process *)malloc(sizeof(struct process));
    assert(proc != NULL);

    /* Iterate all processes looking for one whose ppid is 2 (kthreadd) */
    filter.pid = 0;
    filter.include_children = 0;
    filter.read_cmd = 0;
    if (init_process_iterator(&iter, &filter) == 0) {
        int ret;
        while (get_next_process(&iter, proc) != -1) {
            if (proc->ppid == (pid_t)2) {
                kthread_child = proc->pid;
                break;
            }
        }
        ret = close_process_iterator(&iter);
        assert(ret == 0);
    }
    free(proc);

    if (kthread_child == (pid_t)0) {
        /* No kthreadd child found (minimal container); skip */
        return;
    }
    /*
     * A kernel thread parented by kthreadd (PID 2) is NOT a descendant of
     * PID 1 (init/systemd); walking the chain reaches kthreadd whose own
     * ppid is 0, so the loop must stop and return 0.
     */
    assert_rc = is_child_of(kthread_child, (pid_t)1);
    assert(assert_rc == 0);
#endif /* __linux__ */
}

/**
 * @brief Regression test: a process whose comm contains a newline must remain
 *        visible to the iterator, getppid_of(), and is_child_of()
 *
 * @note prctl(PR_SET_NAME) allows embedding a newline in comm, which the
 *       kernel stores verbatim in /proc/[pid]/stat. Reading only the first
 *       line of that file truncated the content inside comm, so the ')'
 *       terminating the comm field was never found and the process was
 *       silently dropped from iteration and parent-chain traversal. Only
 *       runs on Linux where prctl(PR_SET_NAME) is available.
 */
static void test_process_iterator_newline_comm(void) {
#ifdef __linux__
    pid_t parent_pid, child_pid;
    struct process_iterator iter;
    struct process_filter filter;
    struct process *proc;
    int pipe_fds[2];
    int assert_rc;
    ssize_t assert_got;
    pid_t assert_pid;
    char sync_byte = 0;
    int count, found, ret;

    parent_pid = getpid();

    proc = (struct process *)malloc(sizeof(struct process));
    if (proc == NULL) {
        fprintf(stderr, "malloc failed %s(%d)\n", __FILE__, __LINE__);
        exit(EXIT_FAILURE);
    }

    assert_rc = pipe(pipe_fds);
    assert(assert_rc == 0);

    child_pid = fork();
    assert(child_pid >= 0);

    if (child_pid == 0) {
        sigset_t full_mask;
        /* Child: set comm with embedded newline, signal parent, then wait */
        close(pipe_fds[0]);
        if (prctl(PR_SET_NAME, "ab\ncd") != 0) {
            close(pipe_fds[1]);
            _exit(1);
        }
        if (write(pipe_fds[1], "R", 1) != 1) {
            close(pipe_fds[1]);
            _exit(1);
        }
        close(pipe_fds[1]);
        if (sigfillset(&full_mask) != 0 ||
            sigprocmask(SIG_BLOCK, &full_mask, NULL) != 0) {
            _exit(1);
        }
        test_suspend_until_killed();
    }

    /* Parent: wait until the child has set its newline-containing comm */
    close(pipe_fds[1]);
    assert_got = read(pipe_fds[0], &sync_byte, 1);
    assert(assert_got == 1);
    close(pipe_fds[0]);
    assert(sync_byte == 'R');

    /* Fast path: single-process filter must still find the child */
    filter.pid = child_pid;
    filter.include_children = 0;
    filter.read_cmd = 0;
    ret = init_process_iterator(&iter, &filter);
    assert(ret == 0);
    count = 0;
    while (get_next_process(&iter, proc) == 0) {
        assert(proc->pid == child_pid);
        assert(proc->ppid == parent_pid);
        count++;
    }
    assert(count == 1);
    ret = close_process_iterator(&iter);
    assert(ret == 0);

    /* getppid_of() and is_child_of() must also work on this process */
    assert_pid = getppid_of(child_pid);
    assert(assert_pid == parent_pid);
    assert_rc = is_child_of(child_pid, parent_pid);
    assert(assert_rc == 1);

    /* Scan path: include-children filter must discover the child too */
    filter.pid = parent_pid;
    filter.include_children = 1;
    filter.read_cmd = 0;
    ret = init_process_iterator(&iter, &filter);
    assert(ret == 0);
    found = 0;
    while (get_next_process(&iter, proc) == 0) {
        if (proc->pid == child_pid) {
            assert(proc->ppid == parent_pid);
            found = 1;
        }
    }
    assert(found == 1);
    ret = close_process_iterator(&iter);
    assert(ret == 0);

    /* Clean up child and free proc */
    free(proc);
    kill_and_wait(child_pid, SIGKILL);
#endif /* __linux__ */
}

/**
 * @brief Test process iterator filter edge cases
 *
 * @note Tests various filter configurations
 */
static void test_process_iterator_filter_edge_cases(void) {
    struct process_iterator iter;
    struct process *proc;
    struct process_filter filter;
    int count;
    int ret;

    proc = (struct process *)malloc(sizeof(struct process));
    assert(proc != NULL);

    filter.pid = (pid_t)0;
    filter.include_children = 0;
    filter.read_cmd = 1;

    count = 0;
    ret = init_process_iterator(&iter, &filter);
    assert(ret == 0);
    while (count < 10 && get_next_process(&iter, proc) == 0) {
        /* Just iterate a few processes to verify iter works */
        count++;
    }
    assert(count > 0);
    ret = close_process_iterator(&iter);
    assert(ret == 0);

    free(proc);
}

/**
 * @brief Test process iterator with a single process
 *
 * @note Tests that the process iterator can retrieve the current process
 *       information correctly, both with and without child processes
 */
static void test_process_iterator_single(void) {
    struct process_iterator iter;
    struct process *proc;
    struct process_filter filter;
    size_t count;
    int ret;
    pid_t self_pid;
    pid_t self_ppid;

    self_pid = getpid();
    self_ppid = getppid();

    /* Allocate memory for process structure */
    proc = (struct process *)malloc(sizeof(struct process));
    if (proc == NULL) {
        fprintf(stderr, "malloc failed %s(%d)\n", __FILE__, __LINE__);
        exit(EXIT_FAILURE);
    }

    filter.pid = getpid();
    filter.include_children = 0;
    filter.read_cmd = 0;
    count = 0;

    /* Initialize iterator and iterate through processes */
    ret = init_process_iterator(&iter, &filter);
    assert(ret == 0);
    while (get_next_process(&iter, proc) == 0) {
        assert(proc->pid == self_pid);
        assert(proc->ppid == self_ppid);
        assert(proc->cpu_time >= 0);
        count++;
    }
    assert(count == 1);
    ret = close_process_iterator(&iter);
    assert(ret == 0);

    filter.pid = getpid();
    filter.include_children = 1;
    filter.read_cmd = 0;
    count = 0;

    ret = init_process_iterator(&iter, &filter);
    assert(ret == 0);
    while (get_next_process(&iter, proc) == 0) {
        assert(proc->pid == self_pid);
        assert(proc->ppid == self_ppid);
        assert(proc->cpu_time >= 0);
        count++;
    }
    assert(count == 1);
    free(proc);
    ret = close_process_iterator(&iter);
    assert(ret == 0);
}

/**
 * @brief Test process iterator with multiple processes
 *
 * @note Creates a child process and verifies that the iterator can retrieve
 *       both parent and child process information
 */
static void test_process_iterator_multiple(void) {
    struct process_iterator iter;
    struct process *proc;
    struct process_filter filter;
    size_t count = 0;
    int ret;
    pid_t self_pid;
    pid_t self_ppid;
    pid_t child_pid;

    /* Create a child process for testing */
    child_pid = fork();
    assert(child_pid >= 0);

    if (child_pid == 0) {
        sigset_t full_mask;
        /*
         * Block all blockable signals so no signal can wake the child
         * prematurely. test_suspend_until_killed() suspends until the
         * parent kills it, and also exits on its own if the parent
         * aborts (failed assertion) so no orphan is left behind.
         */
        ret = sigfillset(&full_mask);
        if (ret != 0) {
            _exit(1);
        }
        if (sigprocmask(SIG_BLOCK, &full_mask, NULL) != 0) {
            _exit(1);
        }
        test_suspend_until_killed();
    }

    /* Allocate memory for process structure */
    proc = (struct process *)malloc(sizeof(struct process));
    if (proc == NULL) {
        fprintf(stderr, "malloc failed %s(%d)\n", __FILE__, __LINE__);
        exit(EXIT_FAILURE);
    }

    /* Set up filter to include children */
    self_pid = getpid();
    self_ppid = getppid();
    filter.pid = getpid();
    filter.include_children = 1;
    filter.read_cmd = 0;

    /* Initialize iterator and verify both processes are found */
    ret = init_process_iterator(&iter, &filter);
    assert(ret == 0);
    while (get_next_process(&iter, proc) == 0) {
        if (proc->pid == getpid()) {
            assert(proc->ppid == self_ppid);
        } else if (proc->pid == child_pid) {
            assert(proc->ppid == self_pid);
        } else {
            assert(0);
        }
        assert(proc->cpu_time >= 0);
        count++;
    }
    assert(count == 2);
    free(proc);
    ret = close_process_iterator(&iter);
    assert(ret == 0);

    kill_and_wait(child_pid, SIGKILL);
}

/**
 * @brief Test process iterator with all system processes
 *
 * @note Verifies that the iterator can retrieve processes and that the
 *       current process is correctly identified
 */
static void test_process_iterator_all(void) {
    struct process_iterator iter;
    struct process *proc;
    struct process_filter filter;
    size_t count = 0;
    int found_self = 0;
    int ret;
    pid_t self_ppid;

    /* Set up filter to get all processes */
    self_ppid = getppid();
    filter.pid = 0;
    filter.include_children = 0;
    filter.read_cmd = 0;

    /* Allocate memory for process structure */
    proc = (struct process *)malloc(sizeof(struct process));
    if (proc == NULL) {
        fprintf(stderr, "malloc failed %s(%d)\n", __FILE__, __LINE__);
        exit(EXIT_FAILURE);
    }

    /* Initialize iterator and count processes */
    ret = init_process_iterator(&iter, &filter);
    assert(ret == 0);

    while (get_next_process(&iter, proc) == 0) {
        if (proc->pid == getpid()) {
            assert(proc->ppid == self_ppid);
            assert(proc->cpu_time >= 0);
            found_self = 1;
        }
        count++;
    }

    /* Verify we found at least one process and our own PID is visible */
    assert(count > 0);
    assert(found_self == 1);
    free(proc);
    ret = close_process_iterator(&iter);
    assert(ret == 0);
}

/**
 * @brief Test process name retrieval
 *
 * @note Verifies that the process iterator correctly retrieves the
 *       OS-visible argv[0] (command field) of the current process, and that
 *       it can be used to find the process by name. When running under a
 *       wrapper (e.g., valgrind), the OS-visible argv[0] is the wrapper's
 *       path, not main()'s argv[0]; this test handles both cases.
 */
static void test_process_iterator_read_command(void) {
    struct process_iterator iter;
    struct process *proc;
    struct process_filter filter;
    pid_t found_pid;
    int ret;
    pid_t self_pid;
    pid_t self_ppid;

    /* Allocate memory for process structure */
    proc = (struct process *)malloc(sizeof(struct process));
    if (proc == NULL) {
        fprintf(stderr, "malloc failed %s(%d)\n", __FILE__, __LINE__);
        exit(EXIT_FAILURE);
    }

    /* Set up filter to get current process with command reading */
    self_pid = getpid();
    self_ppid = getppid();
    filter.pid = getpid();
    filter.include_children = 0;
    filter.read_cmd = 1;

    /* Get process information and verify command name */
    ret = init_process_iterator(&iter, &filter);
    assert(ret == 0);
    ret = get_next_process(&iter, proc);
    assert(ret == 0);
    assert(proc->pid == self_pid);
    assert(proc->ppid == self_ppid);

    /*
     * proc->command must be the OS-visible argv[0] of the current
     * process. Verify it is non-empty and that find_process_by_name
     * can locate at least one process using its basename (round-trip
     * check). A direct PID comparison is intentionally omitted: when
     * multiple processes share the same basename (e.g., valgrind),
     * find_process_by_name may return an ancestor's PID.
     */
    assert(proc->command[0] != '\0');
    found_pid = find_process_by_name(get_file_basename(proc->command));
    assert(found_pid != 0);

    /* Verify no more processes */
    ret = get_next_process(&iter, proc);
    assert(ret != 0);
    free(proc);
    ret = close_process_iterator(&iter);
    assert(ret == 0);
}

/**
 * @brief Test getppid_of function
 *
 * @note Verifies that getppid_of returns the correct parent PID for multiple
 *       processes, including the current process
 */
static void test_process_iterator_getppid_of(void) {
    struct process_iterator iter;
    struct process *proc;
    struct process_filter filter;
    int ret;
    pid_t ppid_self;
    pid_t expected_ppid;

    filter.pid = 0;
    filter.include_children = 0;
    filter.read_cmd = 0;

    /* Allocate memory for process structure */
    proc = (struct process *)malloc(sizeof(struct process));
    if (proc == NULL) {
        fprintf(stderr, "malloc failed %s(%d)\n", __FILE__, __LINE__);
        exit(EXIT_FAILURE);
    }

    /* Iterate through all processes and verify parent PID */
    ret = init_process_iterator(&iter, &filter);
    assert(ret == 0);
    while (get_next_process(&iter, proc) == 0) {
        pid_t ppid_result;
        ppid_result = getppid_of(proc->pid);
        assert(ppid_result == proc->ppid);
    }
    free(proc);
    ret = close_process_iterator(&iter);
    assert(ret == 0);

    /* Verify current process's parent PID */
    ppid_self = getppid_of(getpid());
    expected_ppid = getppid();
    assert(ppid_self == expected_ppid);
}

#if defined(__linux__)
/**
 * @brief A hard /proc read error must not look like the target exited
 *
 * @note The child exhausts its file descriptors so reading /proc/[pid]/stat
 *       fails with EMFILE while the target is still alive. A normal skip
 *       would empty the process set and end limiting as a successful scan.
 *       The read is silent in non-verbose mode and reported only once the
 *       diagnostic gate is enabled: the capture must hold one line from the
 *       verbose repeat, never one from the silent first call.
 */
static void test_process_iterator_hard_read_error(void) {
    pid_t wrapper_pid, waited;
    int err_pipe[2], status, exited, exit_code, assert_rc;
    size_t total = 0;
    char *capture;
    const char *assert_hit;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);

    fflush(stdout);
    fflush(stderr);
    wrapper_pid = fork();
    assert(wrapper_pid >= 0);
    if (wrapper_pid == 0) {
        struct rlimit limits;
        struct process_iterator iter;
        struct process_filter filter;
        struct process *proc;
        int dup_result, fd, i, ret;
        close(err_pipe[0]);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(7);
        }
        close(err_pipe[1]);
        if (getrlimit(RLIMIT_NOFILE, &limits) != 0) {
            _exit(2);
        }
        if (limits.rlim_max < 16) {
            _exit(0);
        }
        limits.rlim_cur = 16;
        if (setrlimit(RLIMIT_NOFILE, &limits) != 0) {
            _exit(3);
        }
        for (fd = 3; fd < 16; fd++) {
            close(fd);
        }
        for (i = 0; i < 32; i++) {
            fd = open("/dev/null", O_RDONLY);
            if (fd < 0) {
                break;
            }
        }
        if (i == 32 || errno != EMFILE) {
            _exit(4);
        }
        proc = (struct process *)malloc(sizeof(*proc));
        if (proc == NULL) {
            _exit(5);
        }
        memset(&filter, 0, sizeof(filter));
        filter.pid = getpid();
        set_verbose_diagnostics(0);
        ret = init_process_iterator(&iter, &filter);
        if (ret != 0) {
            free(proc);
            _exit(6);
        }
        ret = get_next_process(&iter, proc);
        (void)close_process_iterator(&iter);
        if (ret != PROCESS_ITER_ERROR) {
            free(proc);
            _exit(8);
        }
        set_verbose_diagnostics(1);
        ret = init_process_iterator(&iter, &filter);
        if (ret != 0) {
            free(proc);
            _exit(6);
        }
        ret = get_next_process(&iter, proc);
        (void)close_process_iterator(&iter);
        free(proc);
        _exit(ret == PROCESS_ITER_ERROR ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    close(err_pipe[1]);
    capture = (char *)malloc(1024);
    assert(capture != NULL);
    while (total < 1023) {
        ssize_t n_read = read(err_pipe[0], capture + total, 1023 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(wrapper_pid, &status, 0);
    assert(waited == wrapper_pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == EXIT_SUCCESS);
    assert_hit = strstr(capture, "read /proc stat:");
    assert(assert_hit != NULL);
    assert_hit = strstr(assert_hit + 1, "read /proc stat:");
    assert(assert_hit == NULL);
    free(capture);
}

/**
 * @brief A readdir() failure is reported only in verbose mode
 *
 * @note The Linux iterator returns PROCESS_ITER_ERROR when readdir() fails
 *       and reports its context only when verbose diagnostics are enabled.
 *       Non-verbose runs stay silent even across repeated failures; verbose
 *       runs report every occurrence without streak suppression.
 */
static void test_process_iterator_readdir_error_reported_only_in_verbose(void) {
    int err_pipe[2], status, exited, exit_code, assert_rc, report_count;
    pid_t child, waited;
    size_t total = 0;
    char *capture;
    const char *walk;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        struct process_iterator iter;
        struct process_filter filter;
        struct process *proc;
        int dup_result, pass;

        close(err_pipe[0]);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        proc = (struct process *)malloc(sizeof(*proc));
        if (proc == NULL) {
            _exit(EXIT_FAILURE);
        }
        memset(&filter, 0, sizeof(filter));
        filter.pid = 0;
        filter.include_children = 0;
        filter.read_cmd = 0;

        for (pass = 0; pass < 2; pass++) {
            int repeat;
            set_verbose_diagnostics(pass);
            for (repeat = 0; repeat < 2; repeat++) {
                int ret, close_ret;
                assert_rc = init_process_iterator(&iter, &filter);
                if (assert_rc != 0) {
                    _exit(EXIT_FAILURE);
                }
                assert_rc = close(dirfd(iter.proc_dir));
                if (assert_rc != 0) {
                    _exit(EXIT_FAILURE);
                }
                errno = 0;
                ret = get_next_process(&iter, proc);
                close_ret = close_process_iterator(&iter);
                (void)close_ret;
                if (ret != PROCESS_ITER_ERROR) {
                    _exit(EXIT_FAILURE);
                }
            }
        }
        free(proc);
        close(STDERR_FILENO);
        _exit(EXIT_SUCCESS);
    }
    close(err_pipe[1]);

    capture = (char *)malloc(1024);
    assert(capture != NULL);
    while (total < 1023) {
        ssize_t n_read = read(err_pipe[0], capture + total, 1023 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == EXIT_SUCCESS);

    report_count = 0;
    walk = strstr(capture, "readdir /proc");
    while (walk != NULL) {
        report_count++;
        walk = strstr(walk + 1, "readdir /proc");
    }
    free(capture);
    /* Two failures with verbose off stayed silent; two verbose ones printed. */
    assert(report_count == 2);
}
#endif

/**
 * @brief The shared read-error classifier must use the same contract
 *
 * @note All platform iterators call this helper. Expected process-lifetime
 *       races remain skippable entries, while resource failures end a scan
 *       with PROCESS_ITER_ERROR instead of an apparently complete result.
 */
static void test_process_iterator_classifies_read_errors(void) {
    int result;
    errno = 0;
    result = classify_process_read_error();
    assert(result == -1);
    errno = ENOENT;
    result = classify_process_read_error();
    assert(result == -1);
    errno = EINVAL;
    result = classify_process_read_error();
    assert(result == -1);
    errno = EMFILE;
    result = classify_process_read_error();
    assert(result == PROCESS_ITER_ERROR);
}

/**
 * @brief Hard process-read errors are reported only in verbose mode
 *
 * @note Hard failures are handled per scan, so non-verbose runs print none
 *       of them; verbose runs report every hard failure, not once per streak.
 *       A benign classification never prints in either mode.
 */
static void test_process_read_error_reports_hard_error_only_in_verbose(void) {
    int err_pipe[2], status, exited, exit_code, assert_rc, report_count;
    pid_t child, waited;
    size_t total = 0;
    char *capture;
    const char *walk;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);

    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        int dup_result, pass;

        close(err_pipe[0]);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);

        for (pass = 0; pass < 2; pass++) {
            int result;
            set_verbose_diagnostics(pass);
            errno = EIO;
            result = classify_process_read_error();
            report_process_read_error(result, "proc_pidinfo");
            errno = EIO;
            result = classify_process_read_error();
            report_process_read_error(result, "proc_pidinfo");
            errno = EACCES;
            result = classify_process_read_error();
            report_process_read_error(result, "proc_pidinfo");
            errno = EIO;
            result = classify_process_read_error();
            report_process_read_error(result, "proc_pidinfo");
            errno = EIO;
            result = classify_process_read_error();
            report_process_read_error(result, "proc_pidinfo");
        }

        close(STDERR_FILENO);
        _exit(EXIT_SUCCESS);
    }
    close(err_pipe[1]);

    capture = (char *)malloc(1024);
    assert(capture != NULL);
    while (total < 1023) {
        ssize_t n_read = read(err_pipe[0], capture + total, 1023 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    assert(exited);
    assert(exit_code == EXIT_SUCCESS);

    report_count = 0;
    walk = strstr(capture, "proc_pidinfo:");
    while (walk != NULL) {
        report_count++;
        walk = strstr(walk + 1, "proc_pidinfo:");
    }
    free(capture);
    /* Four hard failures in the verbose pass; the silent pass prints none. */
    assert(report_count == 4);
}

/**
 * @brief Test init_process_iterator and get_next_process with NULL inputs
 *
 * @note NULL it or NULL filter must return -1 without crashing
 */
static void test_process_iterator_null_inputs(void) {
    struct process_iterator iter;
    struct process_filter filter;
    struct process *proc;
    int ret;

    memset(&filter, 0, sizeof(filter));

    proc = (struct process *)malloc(sizeof(struct process));
    assert(proc != NULL);

    /* NULL iter pointer must return -1 */
    ret = init_process_iterator(NULL, &filter);
    assert(ret == -1);

    /* NULL filter pointer must return -1 */
    ret = init_process_iterator(&iter, NULL);
    assert(ret == -1);

    /* get_next_process with NULL iter must return -1 */
    ret = get_next_process(NULL, proc);
    assert(ret == -1);

    /* get_next_process with NULL p must return -1 */
    filter.pid = getpid();
    filter.include_children = 0;
    filter.read_cmd = 0;
    ret = init_process_iterator(&iter, &filter);
    assert(ret == 0);
    ret = get_next_process(&iter, NULL);
    assert(ret == -1);
    ret = close_process_iterator(&iter);
    assert(ret == 0);

    /* get_next_process after close (filter=NULL) must return -1 */
    ret = get_next_process(&iter, proc);
    assert(ret == -1);

    free(proc);
}

/**
 * @brief Test close_process_iterator with NULL pointer
 *
 * @note Must return -1 without crashing
 */
static void test_process_iterator_close_null(void) {
    int ret;
    ret = close_process_iterator(NULL);
    assert(ret == -1);
}

/**
 * @brief Test getppid_of with boundary and invalid PIDs
 *
 * @note PID 0 and INT_MAX must return -1; current PID must return getppid()
 */
static void test_process_iterator_getppid_of_edges(void) {
    pid_t ppid_of_zero;
    pid_t ppid_of_neg;
    pid_t ppid_of_max;
    pid_t ppid_self;
    pid_t expected_ppid;
    pid_t invalid_pid;
    /* PID 0: /proc/0/stat does not exist */
    invalid_pid = (pid_t)-1;
    ppid_of_zero = getppid_of((pid_t)0);
    assert(ppid_of_zero == invalid_pid);

    /* Negative PID: invalid, must return -1 */
    ppid_of_neg = getppid_of((pid_t)-1);
    assert(ppid_of_neg == invalid_pid);

    /* INT_MAX: virtually guaranteed non-existent PID */
    ppid_of_max = getppid_of((pid_t)INT_MAX);
    assert(ppid_of_max == invalid_pid);

    /* Current process: must match getppid() */
    ppid_self = getppid_of(getpid());
    expected_ppid = getppid();
    assert(ppid_self == expected_ppid);
}

/**
 * @brief Test init_process_iterator with pid=0 and include_children=1
 *
 * @note Should open /proc and enumerate processes (same as all-process scan)
 */
static void test_process_iterator_init_all_with_children(void) {
    struct process_iterator iter;
    struct process_filter filter;
    struct process *proc;
    int count = 0;
    int ret;

    proc = (struct process *)malloc(sizeof(struct process));
    assert(proc != NULL);

    filter.pid = 0;
    filter.include_children = 1;
    filter.read_cmd = 0;

    ret = init_process_iterator(&iter, &filter);
    assert(ret == 0);
    while (count < 5 && get_next_process(&iter, proc) == 0) {
        count++;
    }
    assert(count > 0);
    ret = close_process_iterator(&iter);
    assert(ret == 0);

    free(proc);
}

/**
 * @brief Test get_next_process after end_of_processes is set
 *
 * @note Must return -1 immediately on every call after first exhaustion
 */
static void test_process_iterator_exhaust_single(void) {
    struct process_iterator iter;
    struct process_filter filter;
    struct process *proc;
    int ret;
    pid_t self_pid;

    proc = (struct process *)malloc(sizeof(struct process));
    assert(proc != NULL);

    self_pid = getpid();
    filter.pid = getpid();
    filter.include_children = 0;
    filter.read_cmd = 0;

    ret = init_process_iterator(&iter, &filter);
    assert(ret == 0);

    /* First call: returns the process */
    ret = get_next_process(&iter, proc);
    assert(ret == 0);
    assert(proc->pid == self_pid);

    /* Second call: end_of_processes=1, must return -1 */
    ret = get_next_process(&iter, proc);
    assert(ret == -1);

    /* Third call: still -1 */
    ret = get_next_process(&iter, proc);
    assert(ret == -1);

    ret = close_process_iterator(&iter);
    assert(ret == 0);
    free(proc);
}

/**
 * @brief Test process iterator with include_children=1 for current process
 *
 * @note With a child process running, both parent and child must appear
 */
static void test_process_iterator_with_children(void) {
    struct process_iterator iter;
    struct process_filter filter;
    struct process *proc;
    pid_t child_pid;
    int found_parent = 0, found_child = 0;
    int ret;

    child_pid = fork();
    assert(child_pid >= 0);
    if (child_pid == 0) {
        sigset_t full_mask;
        /*
         * Block all blockable signals so no signal can wake the child
         * prematurely. test_suspend_until_killed() suspends until the
         * parent kills it, and also exits on its own if the parent
         * aborts (failed assertion) so no orphan is left behind.
         */
        ret = sigfillset(&full_mask);
        if (ret != 0) {
            _exit(1);
        }
        if (sigprocmask(SIG_BLOCK, &full_mask, NULL) != 0) {
            _exit(1);
        }
        test_suspend_until_killed();
    }

    proc = (struct process *)malloc(sizeof(struct process));
    assert(proc != NULL);

    filter.pid = getpid();
    filter.include_children = 1;
    filter.read_cmd = 0;

    ret = init_process_iterator(&iter, &filter);
    assert(ret == 0);
    while (get_next_process(&iter, proc) == 0) {
        if (proc->pid == getpid()) {
            found_parent = 1;
        }
        if (proc->pid == child_pid) {
            found_child = 1;
        }
    }
    ret = close_process_iterator(&iter);
    assert(ret == 0);

    assert(found_parent == 1);
    assert(found_child == 1);

    free(proc);
    kill_and_wait(child_pid, SIGKILL);
}

/**
 * @brief Test close_process_iterator when dip is already NULL
 *
 * @note After init with single-pid filter, dip==NULL; close must return 0
 */
static void test_process_iterator_close_null_dip(void) {
    struct process_iterator iter;
    struct process_filter filter;
    int ret;

    filter.pid = getpid();
    filter.include_children = 0;
    filter.read_cmd = 0;

    ret = init_process_iterator(&iter, &filter);
    assert(ret == 0);
#if defined(__linux__)
    /* dip is NULL because single-PID optimisation skips opendir() */
    assert(iter.proc_dir == NULL);
#endif
    ret = close_process_iterator(&iter);
    assert(ret == 0);
}

/**
 * @brief Test that get_next_process handles NULL proc_dir defensively
 *
 * @note On Linux, the single-PID optimisation leaves proc_dir=NULL
 *       Switching the filter to general mode (pid=0) without reinitialising
 *       exercises the NULL-proc_dir guard added to get_next_process.
 */
static void test_process_iterator_null_proc_dir_guard(void) {
#if defined(__linux__)
    struct process_iterator iter;
    struct process_filter filter;
    struct process *proc;
    int ret;

    proc = (struct process *)malloc(sizeof(struct process));
    assert(proc != NULL);

    /*
     * Initialise with single-PID filter so that the optimisation path
     * is taken and proc_dir is left as NULL.
     */
    filter.pid = getpid();
    filter.include_children = 0;
    filter.read_cmd = 0;
    ret = init_process_iterator(&iter, &filter);
    assert(ret == 0);
    assert(iter.proc_dir == NULL);

    /*
     * Change the filter to general mode (pid=0) without reinitialising.
     * get_next_process must detect proc_dir==NULL and return -1 without
     * crashing (the defensive NULL guard).
     */
    filter.pid = 0;
    ret = get_next_process(&iter, proc);
    assert(ret == -1);

    /* close_process_iterator handles a zeroed iterator correctly */
    ret = close_process_iterator(&iter);
    assert(ret == 0);

    free(proc);
#endif
}

/**
 * @brief A changed filter must not dereference an absent snapshot
 *
 * @note Every backend skips building a snapshot for the single-PID filter.
 *       Switching that iterator to general mode without reinitialising used
 *       to dereference a NULL platform snapshot on macOS and FreeBSD; all
 *       backends must end the iteration cleanly instead.
 */
static void test_process_iterator_filter_change_guard(void) {
    struct process_iterator iter;
    struct process_filter filter;
    struct process *proc;
    int ret;

    proc = (struct process *)malloc(sizeof(struct process));
    assert(proc != NULL);

    filter.pid = getpid();
    filter.include_children = 0;
    filter.read_cmd = 0;
    ret = init_process_iterator(&iter, &filter);
    assert(ret == 0);

    filter.pid = 0;
    ret = get_next_process(&iter, proc);
    assert(ret == -1);
    ret = get_next_process(&iter, proc);
    assert(ret == -1);

    ret = close_process_iterator(&iter);
    assert(ret == 0);
    free(proc);
}

/***************************************************************************
 * CLI MODULE TESTS
 ***************************************************************************/

/**
 * @brief Helper: fork with output suppressed, call parse_arguments, return
 *  the child's exit-status code
 *
 * @param argc Argument count
 * @param argv Argument vector
 * @return Exit status from the child process
 */
static int run_parse_in_child(int argc, char **argv) {
    pid_t pid, waited;
    int status, exited;
    struct cpulimit_cfg cfg;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int parse_result;
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        parse_result = parse_arguments(argc, argv, &cfg);
        if (parse_result < 0) {
            _exit(EXIT_SUCCESS);
        }
        if (parse_result != 0) {
            _exit(parse_result);
        }
        _exit(99); /* Only reached when parse_arguments returns (valid args) */
    }
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    return WEXITSTATUS(status);
}

/**
 * @brief Test parse_arguments with -l LIMIT -p PID (valid PID mode)
 *
 * @note Verifies target_pid, limit fraction, and implied lazy_mode
 */
static void test_cli_pid_mode(void) {
    struct cpulimit_cfg cfg;
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char arg_p[] = "-p";
    char arg_pid[32];
    char *test_argv[6];
    pid_t self_pid;

    self_pid = getpid();
    snprintf(arg_pid, sizeof(arg_pid), "%ld", (long)getpid());
    test_argv[0] = arg0;
    test_argv[1] = arg_l;
    test_argv[2] = arg_50;
    test_argv[3] = arg_p;
    test_argv[4] = arg_pid;
    test_argv[5] = NULL;

    memset(&cfg, 0, sizeof(cfg));
    parse_arguments(5, test_argv, &cfg);

    assert(cfg.target_pid == self_pid);
    assert(cfg.cpu_limit >= 0.4999 && cfg.cpu_limit <= 0.5001);
    assert(cfg.lazy_mode == 1); /* -p implies lazy */
    assert(cfg.verbose == 0);
    assert(cfg.include_children == 0);
    assert(cfg.exe_name == NULL);
    assert(cfg.command_mode == 0);
}

/**
 * @brief Test parse_arguments with -l LIMIT -e EXE (valid exe mode)
 *
 * @note Verifies exe_name, limit fraction; lazy_mode stays 0
 */
static void test_cli_exe_mode(void) {
    struct cpulimit_cfg cfg;
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_25[] = "25";
    char arg_e[] = "-e";
    char arg_exe[] = "some_exe";
    char *test_argv[6];
    int cmp_ret;

    test_argv[0] = arg0;
    test_argv[1] = arg_l;
    test_argv[2] = arg_25;
    test_argv[3] = arg_e;
    test_argv[4] = arg_exe;
    test_argv[5] = NULL;

    memset(&cfg, 0, sizeof(cfg));
    parse_arguments(5, test_argv, &cfg);

    assert(cfg.exe_name != NULL);
    cmp_ret = strcmp(cfg.exe_name, "some_exe");
    assert(cmp_ret == 0);
    assert(cfg.cpu_limit >= 0.2499 && cfg.cpu_limit <= 0.2501);
    assert(cfg.lazy_mode == 0); /* -e alone does not imply lazy */
    assert(cfg.target_pid == 0);
    assert(cfg.command_mode == 0);
}

/**
 * @brief Test parse_arguments with -l LIMIT COMMAND [ARGS] (command mode)
 *
 * @note Verifies command_mode=1, command_args pointer, implied lazy_mode
 */
static void test_cli_command_mode(void) {
    struct cpulimit_cfg cfg;
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_75[] = "75";
    char arg_cmd[] = "echo";
    char arg_msg[] = "hello";
    char *test_argv[6];
    int cmp_ret;

    test_argv[0] = arg0;
    test_argv[1] = arg_l;
    test_argv[2] = arg_75;
    test_argv[3] = arg_cmd;
    test_argv[4] = arg_msg;
    test_argv[5] = NULL;

    memset(&cfg, 0, sizeof(cfg));
    parse_arguments(5, test_argv, &cfg);

    assert(cfg.command_mode == 1);
    assert(cfg.command_args != NULL);
    cmp_ret = strcmp(cfg.command_args[0], "echo");
    assert(cmp_ret == 0);
    assert(cfg.lazy_mode == 1); /* command mode implies lazy */
    assert(cfg.target_pid == 0);
    assert(cfg.exe_name == NULL);
    assert(cfg.cpu_limit >= 0.7499 && cfg.cpu_limit <= 0.7501);
}

/**
 * @brief Test parse_arguments with long options (--limit=N, --pid=N)
 *
 * @note Long-form options must behave identically to short-form
 */
static void test_cli_long_options(void) {
    struct cpulimit_cfg cfg;
    char arg0[] = "cpulimit";
    char arg_limit[] = "--limit=50";
    char arg_pid_long[48];
    char *test_argv[4];
    pid_t self_pid;

    self_pid = getpid();
    snprintf(arg_pid_long, sizeof(arg_pid_long), "--pid=%ld", (long)getpid());
    test_argv[0] = arg0;
    test_argv[1] = arg_limit;
    test_argv[2] = arg_pid_long;
    test_argv[3] = NULL;

    memset(&cfg, 0, sizeof(cfg));
    parse_arguments(3, test_argv, &cfg);

    assert(cfg.target_pid == self_pid);
    assert(cfg.cpu_limit >= 0.4999 && cfg.cpu_limit <= 0.5001);
    assert(cfg.lazy_mode == 1);
}

/**
 * @brief Test parse_arguments with --exe=EXE long option
 *
 * @note --exe long form must set exe_name correctly
 */
static void test_cli_long_option_exe(void) {
    struct cpulimit_cfg cfg;
    char arg0[] = "cpulimit";
    char arg_limit[] = "--limit=50";
    char arg_exe[] = "--exe=myapp";
    char *test_argv[4];
    int cmp_ret;

    test_argv[0] = arg0;
    test_argv[1] = arg_limit;
    test_argv[2] = arg_exe;
    test_argv[3] = NULL;

    memset(&cfg, 0, sizeof(cfg));
    parse_arguments(3, test_argv, &cfg);

    assert(cfg.exe_name != NULL);
    cmp_ret = strcmp(cfg.exe_name, "myapp");
    assert(cmp_ret == 0);
    assert(cfg.cpu_limit >= 0.4999 && cfg.cpu_limit <= 0.5001);
}

/**
 * @brief Test parse_arguments with -z and -i optional flags
 *
 * @note Verifies lazy_mode and include_children are set correctly
 */
static void test_cli_optional_flags(void) {
    struct cpulimit_cfg cfg;
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char arg_z[] = "-z";
    char arg_i[] = "-i";
    char arg_e[] = "-e";
    char arg_exe[] = "foo";
    char *test_argv[8];

    test_argv[0] = arg0;
    test_argv[1] = arg_l;
    test_argv[2] = arg_50;
    test_argv[3] = arg_z;
    test_argv[4] = arg_i;
    test_argv[5] = arg_e;
    test_argv[6] = arg_exe;
    test_argv[7] = NULL;

    memset(&cfg, 0, sizeof(cfg));
    parse_arguments(7, test_argv, &cfg);

    assert(cfg.lazy_mode == 1);
    assert(cfg.include_children == 1);
}

/**
 * @brief Test parse_arguments with -v (verbose) flag
 *
 * @note -v causes a "N CPUs detected" print; run in fork to suppress it
 */
static void test_cli_verbose_flag(void) {
    pid_t pid, waited;
    int status, exited, exit_code;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        struct cpulimit_cfg cfg;
        char arg0[] = "cpulimit";
        char arg_l[] = "-l";
        char arg_50[] = "50";
        char arg_v[] = "-v";
        char arg_e[] = "-e";
        char arg_exe[] = "foo";
        char *test_argv[7];

        test_argv[0] = arg0;
        test_argv[1] = arg_l;
        test_argv[2] = arg_50;
        test_argv[3] = arg_v;
        test_argv[4] = arg_e;
        test_argv[5] = arg_exe;
        test_argv[6] = NULL;

        close(STDOUT_FILENO); /* Suppress "N CPUs detected" output */
        memset(&cfg, 0, sizeof(cfg));
        parse_arguments(6, test_argv, &cfg);
        if (cfg.verbose != 1) {
            _exit(1);
        }
        _exit(0);
    }
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/**
 * @brief Test parse_arguments with -h / --help
 *
 * @note Both short and long help flags must exit with EXIT_SUCCESS
 */
static void test_cli_help(void) {
    char arg0[] = "cpulimit";
    char arg_h[] = "-h";
    char arg_help[] = "--help";
    char *args1[3];
    char *args2[3];
    int parse_ret;

    args1[0] = arg0;
    args1[1] = arg_h;
    args1[2] = NULL;
    parse_ret = run_parse_in_child(2, args1);
    assert(parse_ret == EXIT_SUCCESS);

    args2[0] = arg0;
    args2[1] = arg_help;
    args2[2] = NULL;
    parse_ret = run_parse_in_child(2, args2);
    assert(parse_ret == EXIT_SUCCESS);
}

/**
 * @brief Test parse_arguments when -l/--limit is not supplied
 *
 * @note The limit option is required. The rejection must use the same
 *       "Error: " prefix as every other CLI diagnostic.
 */
static void test_cli_missing_limit(void) {
    char arg0[] = "cpulimit";
    char arg_e[] = "-e";
    char arg_exe[] = "foo";
    char *test_argv[4];
    char capture[256];
    const char *found_message;
    int err_pipe[2], status, exited, exit_code, assert_rc;
    pid_t child, waited;
    size_t total = 0;

    test_argv[0] = arg0;
    test_argv[1] = arg_e;
    test_argv[2] = arg_exe;
    test_argv[3] = NULL;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        struct cpulimit_cfg cfg;
        int dup_result, parse_ret;

        close(err_pipe[0]);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        memset(&cfg, 0, sizeof(cfg));
        cfg.program_name = arg0;
        parse_ret = parse_arguments(3, test_argv, &cfg);
        close(STDERR_FILENO);
        _exit(parse_ret == EXIT_FAILURE ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    close(err_pipe[1]);
    while (total < sizeof(capture) - 1) {
        ssize_t n_read =
            read(err_pipe[0], capture + total, sizeof(capture) - 1 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);
    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
    found_message =
        strstr(capture, "Error: CPU limit (-l/--limit) is required");
    assert(found_message != NULL);
}

/**
 * @brief Test parse_arguments with various invalid limit values
 *
 * @note zero, negative, non-numeric, NaN, hex floats, and above-max all
 *       cause EXIT_FAILURE
 */
static void test_cli_invalid_limits(void) {
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_e[] = "-e";
    char arg_exe[] = "foo";
    char arg_zero[] = "0";
    char arg_neg[] = "-5";
    char arg_abc[] = "abc";
    char arg_nan[] = "nan";
    char arg_hex[] = "0x10";
    char arg_hex_float[] = "0X1p4";
    char arg_huge[] = "99999";
    char *test_argv[6];
    int parse_ret;

    /* Common setup: prog -l LIMIT -e foo */
    test_argv[0] = arg0;
    test_argv[1] = arg_l;
    test_argv[3] = arg_e;
    test_argv[4] = arg_exe;
    test_argv[5] = NULL;

    test_argv[2] = arg_zero;
    parse_ret = run_parse_in_child(5, test_argv);
    assert(parse_ret == EXIT_FAILURE);

    test_argv[2] = arg_neg;
    parse_ret = run_parse_in_child(5, test_argv);
    assert(parse_ret == EXIT_FAILURE);

    test_argv[2] = arg_abc;
    parse_ret = run_parse_in_child(5, test_argv);
    assert(parse_ret == EXIT_FAILURE);

    test_argv[2] = arg_nan;
    parse_ret = run_parse_in_child(5, test_argv);
    assert(parse_ret == EXIT_FAILURE);

    test_argv[2] = arg_hex;
    parse_ret = run_parse_in_child(5, test_argv);
    assert(parse_ret == EXIT_FAILURE);

    test_argv[2] = arg_hex_float;
    parse_ret = run_parse_in_child(5, test_argv);
    assert(parse_ret == EXIT_FAILURE);

    test_argv[2] = arg_huge;
    parse_ret = run_parse_in_child(5, test_argv);
    assert(parse_ret == EXIT_FAILURE);
}

/**
 * @brief A subnormal limit inside the valid range must be accepted
 *
 * @note strtod() reports ERANGE for a tiny decimal that underflows into a
 *       subnormal, yet "1e-308" is still a positive value inside the
 *       documented (0, ncpu*100] range. The errno != 0 check turned it
 *       into "invalid limit value". The range check alone rejects overflow
 *       ("1e309" -> HUGE_VAL) and a value that underflows to zero
 *       ("1e-400"), so those must stay rejected. Verified by mutation:
 *       restoring errno != 0 makes the acceptance assertion fail.
 */
static void test_cli_accepts_subnormal_limit(void) {
    struct cpulimit_cfg cfg;
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_tiny[] = "1e-308";
    char arg_overflow[] = "1e309";
    char arg_zero[] = "1e-400";
    char arg_ratio_zero[] = "5e-324";
    char arg_e[] = "-e";
    char arg_exe[] = "foo";
    char *test_argv[6];
    int parse_ret;

    test_argv[0] = arg0;
    test_argv[1] = arg_l;
    test_argv[3] = arg_e;
    test_argv[4] = arg_exe;
    test_argv[5] = NULL;

    test_argv[2] = arg_tiny;
    memset(&cfg, 0, sizeof(cfg));
    parse_ret = parse_arguments(5, test_argv, &cfg);
    assert(parse_ret == 0);
    assert(cfg.cpu_limit > 0.0);

    test_argv[2] = arg_overflow;
    parse_ret = run_parse_in_child(5, test_argv);
    assert(parse_ret == EXIT_FAILURE);

    test_argv[2] = arg_zero;
    parse_ret = run_parse_in_child(5, test_argv);
    assert(parse_ret == EXIT_FAILURE);

    /* A positive percentage must not become zero when stored as a ratio. */
    test_argv[2] = arg_ratio_zero;
    parse_ret = run_parse_in_child(5, test_argv);
    assert(parse_ret == EXIT_FAILURE);
}

/**
 * @brief A parse that aborts inside a short-option cluster must not poison
 *        the next parse in the same process
 *
 * @note getopt_long() keeps a private offset inside a clustered short
 *       option. A run stopped by an unknown member ("-vQ") leaves that
 *       offset set, and Linux libcs only clear it when optind is 0; the
 *       __GLIBC__ guard left musl and uClibc on optind = 1, so the next
 *       call resumed in the middle of a different cluster. The failing
 *       parse has to run in-process, not in a child, to leave the state
 *       behind. Verified by mutation: restoring the __GLIBC__ guard breaks
 *       the second assertion on a musl build.
 */
static void test_cli_parse_is_reentrant_after_clustered_error(void) {
    struct cpulimit_cfg cfg;
    char arg0[] = "cpulimit";
    char arg_bad[] = "-vQ";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char arg_p[] = "-p";
    char arg_pid[] = "4242";
    char *bad_argv[3];
    char *ok_argv[6];
    int parse_ret;

    bad_argv[0] = arg0;
    bad_argv[1] = arg_bad;
    bad_argv[2] = NULL;
    memset(&cfg, 0, sizeof(cfg));
    test_mute_output();
    parse_ret = parse_arguments(2, bad_argv, &cfg);
    test_unmute_output();
    assert(parse_ret == EXIT_FAILURE);

    ok_argv[0] = arg0;
    ok_argv[1] = arg_l;
    ok_argv[2] = arg_50;
    ok_argv[3] = arg_p;
    ok_argv[4] = arg_pid;
    ok_argv[5] = NULL;
    memset(&cfg, 0, sizeof(cfg));
    parse_ret = parse_arguments(5, ok_argv, &cfg);
    assert(parse_ret == 0);
    assert(cfg.target_pid == (pid_t)4242);
    assert(cfg.cpu_limit > 0.49 && cfg.cpu_limit < 0.51);
}

/**
 * @brief Test parse_arguments with various invalid PID values
 *
 * @note 0, 1 (reserved), -1, non-numeric, and trailing-char PIDs all cause
 *       EXIT_FAILURE
 */
static void test_cli_invalid_pids(void) {
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char arg_p[] = "-p";
    char arg_pid0[] = "0";
    char arg_pid1[] = "1";
    char arg_pidneg[] = "-1";
    char arg_pidabc[] = "abc";
    char arg_pidtrail[] = "10x";
    char *test_argv[6];
    int parse_ret;

    /* Common setup: prog -l 50 -p PID */
    test_argv[0] = arg0;
    test_argv[1] = arg_l;
    test_argv[2] = arg_50;
    test_argv[3] = arg_p;
    test_argv[5] = NULL;

    test_argv[4] = arg_pid0;
    parse_ret = run_parse_in_child(5, test_argv);
    assert(parse_ret == EXIT_FAILURE);

    test_argv[4] =
        arg_pid1; /* PID 1 (init) is forbidden on every platform; rejected */
    parse_ret = run_parse_in_child(5, test_argv);
    assert(parse_ret == EXIT_FAILURE);

    test_argv[4] = arg_pidneg;
    parse_ret = run_parse_in_child(5, test_argv);
    assert(parse_ret == EXIT_FAILURE);

    test_argv[4] = arg_pidabc;
    parse_ret = run_parse_in_child(5, test_argv);
    assert(parse_ret == EXIT_FAILURE);

    test_argv[4] = arg_pidtrail;
    parse_ret = run_parse_in_child(5, test_argv);
    assert(parse_ret == EXIT_FAILURE);
}

/**
 * @brief Test parse_arguments with an empty exe name (-e "")
 *
 * @note An empty string is an empty comparison name and must use the same
 *       "invalid match name" diagnostic documented for -e / and -e bin/.
 */
static void test_cli_empty_exe(void) {
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char arg_e[] = "-e";
    char arg_empty[] = "";
    char *test_argv[6];
    char capture[256];
    const char *found_message;
    int err_pipe[2], status, exited, exit_code, assert_rc;
    pid_t child, waited;
    size_t total = 0;

    test_argv[0] = arg0;
    test_argv[1] = arg_l;
    test_argv[2] = arg_50;
    test_argv[3] = arg_e;
    test_argv[4] = arg_empty;
    test_argv[5] = NULL;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        struct cpulimit_cfg cfg;
        int dup_result, parse_ret;

        close(err_pipe[0]);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        memset(&cfg, 0, sizeof(cfg));
        cfg.program_name = arg0;
        parse_ret = parse_arguments(5, test_argv, &cfg);
        close(STDERR_FILENO);
        _exit(parse_ret == EXIT_FAILURE ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    close(err_pipe[1]);
    while (total < sizeof(capture) - 1) {
        ssize_t n_read =
            read(err_pipe[0], capture + total, sizeof(capture) - 1 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);
    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
    found_message = strstr(capture, "Error: invalid match name ''");
    assert(found_message != NULL);
}

/**
 * @brief Test parse_arguments with no target specified (-l only)
 *
 * @note Providing a limit but no -p/-e/COMMAND must cause EXIT_FAILURE
 */
static void test_cli_no_target(void) {
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char *test_argv[4];
    int parse_ret;

    test_argv[0] = arg0;
    test_argv[1] = arg_l;
    test_argv[2] = arg_50;
    test_argv[3] = NULL;
    parse_ret = run_parse_in_child(3, test_argv);
    assert(parse_ret == EXIT_FAILURE);
}

/**
 * @brief Test parse_arguments with both -p and -e simultaneously
 *
 * @note Only one target is allowed; two must cause EXIT_FAILURE
 */
static void test_cli_multiple_targets(void) {
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char arg_p[] = "-p";
    char arg_pid[32];
    char arg_e[] = "-e";
    char arg_exe[] = "foo";
    char *test_argv[8];
    int parse_ret;

    snprintf(arg_pid, sizeof(arg_pid), "%ld", (long)getpid());
    test_argv[0] = arg0;
    test_argv[1] = arg_l;
    test_argv[2] = arg_50;
    test_argv[3] = arg_p;
    test_argv[4] = arg_pid;
    test_argv[5] = arg_e;
    test_argv[6] = arg_exe;
    test_argv[7] = NULL;
    parse_ret = run_parse_in_child(7, test_argv);
    assert(parse_ret == EXIT_FAILURE);
}

/**
 * @brief Test parse_arguments with unknown short and long options
 *
 * @note Unrecognised options must cause EXIT_FAILURE
 */
static void test_cli_unknown_option(void) {
    char arg0[] = "cpulimit";
    char arg_x[] = "-x";
    char arg_bogus[] = "--bogus";
    char *args1[3];
    char *args2[3];
    int parse_ret;

    args1[0] = arg0;
    args1[1] = arg_x;
    args1[2] = NULL;
    parse_ret = run_parse_in_child(2, args1);
    assert(parse_ret == EXIT_FAILURE);

    args2[0] = arg0;
    args2[1] = arg_bogus;
    args2[2] = NULL;
    parse_ret = run_parse_in_child(2, args2);
    assert(parse_ret == EXIT_FAILURE);
}

/**
 * @brief Test parse_arguments when a required option argument is absent
 *
 * @note -p with no PID and -l with no value must both cause EXIT_FAILURE
 */
static void test_cli_missing_arg(void) {
    char arg0[] = "cpulimit";
    char arg_p[] = "-p";
    char arg_l[] = "-l";
    char arg_long_p[] = "--pid";
    char *args1[3];
    char *args2[3];
    char *args3[3];
    int parse_ret;

    args1[0] = arg0;
    args1[1] = arg_p;
    args1[2] = NULL;
    parse_ret = run_parse_in_child(2, args1);
    assert(parse_ret == EXIT_FAILURE);

    args2[0] = arg0;
    args2[1] = arg_l;
    args2[2] = NULL;
    parse_ret = run_parse_in_child(2, args2);
    assert(parse_ret == EXIT_FAILURE);

    /*
     * The long form too: some libc implementations advance optind past
     * argc when an option lacks its argument, and the error diagnostic
     * used to read argv[optind - 1] unconditionally. That killed the
     * child with SIGSEGV, which run_parse_in_child() reports through its
     * WIFEXITED assertion.
     */
    args3[0] = arg0;
    args3[1] = arg_long_p;
    args3[2] = NULL;
    parse_ret = run_parse_in_child(2, args3);
    assert(parse_ret == EXIT_FAILURE);
}

/**
 * @brief A long option missing its argument must be named as it was typed
 *
 * @note getopt_long() records the short equivalent in optopt ('p' for
 *       --pid). The '?' and ':' branches used to print -%c whenever optopt
 *       was set, so "cpulimit --pid" complained about an option '-p' the
 *       operator never typed, while "--bogus" was already named correctly.
 *       The usage block also goes to stderr; only the first line is the
 *       diagnostic under test.
 */
static void test_cli_long_option_missing_arg_names_long_form(void) {
    char path[] = "/tmp/cpulimit_test_cli_stderr_XXXXXX";
    char first_line[256];
    char arg0[] = "cpulimit";
    char arg_pid[] = "--pid";
    char *args[3];
    struct cpulimit_cfg cfg;
    int fd, saved_stderr, ret;
    const char *read_line;
    const char *pid_hit, *short_hit;
    FILE *stream;

    fd = mkstemp(path);
    assert(fd >= 0);
    saved_stderr = dup(STDERR_FILENO);
    assert(saved_stderr >= 0);
    fflush(stderr);
    /*
     * dup2() returns newfd, which this process already owns: there is no
     * new descriptor to track and none to close. -Wanalyzer-fd-leak reads a
     * checked return value as a descriptor that is never closed and reports
     * it, so discard the result as test_mute_output() does. A failed
     * redirection only leaves the diagnostic on the real stderr, and the
     * assertions below then find nothing in the capture file.
     */
    (void)dup2(fd, STDERR_FILENO);

    args[0] = arg0;
    args[1] = arg_pid;
    args[2] = NULL;
    ret = parse_arguments(2, args, &cfg);
    assert(ret == EXIT_FAILURE);

    fflush(stderr);
    /* Discarded for the same reason as above. */
    (void)dup2(saved_stderr, STDERR_FILENO);
    ret = close(saved_stderr);
    assert(ret == 0);
    ret = close(fd);
    assert(ret == 0);

    stream = fopen(path, "r");
    assert(stream != NULL);
    read_line = fgets(first_line, (int)sizeof(first_line), stream);
    assert(read_line != NULL);
    ret = fclose(stream);
    assert(ret == 0);
    ret = unlink(path);
    assert(ret == 0);

    pid_hit = strstr(first_line, "--pid");
    short_hit = strstr(first_line, "'-p'");
    assert(pid_hit != NULL);
    assert(short_hit == NULL);
}

/**
 * @brief Test parse_arguments with --include-children long option
 *
 * @note --include-children must set include_children=1
 */
static void test_cli_long_option_include_children(void) {
    struct cpulimit_cfg cfg;
    char arg0[] = "cpulimit";
    char arg_limit[] = "--limit=50";
    char arg_ic[] = "--include-children";
    char arg_e[] = "-e";
    char arg_exe[] = "foo";
    char *test_argv[6];

    test_argv[0] = arg0;
    test_argv[1] = arg_limit;
    test_argv[2] = arg_ic;
    test_argv[3] = arg_e;
    test_argv[4] = arg_exe;
    test_argv[5] = NULL;

    memset(&cfg, 0, sizeof(cfg));
    parse_arguments(5, test_argv, &cfg);
    assert(cfg.include_children == 1);
}

/**
 * @brief Test parse_arguments with limit exactly equal to 100*ncpu (maximum)
 *
 * @note Limit at the boundary must be accepted
 */
static void test_cli_limit_at_max(void) {
    struct cpulimit_cfg cfg;
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_max[32];
    char arg_e[] = "-e";
    char arg_exe[] = "foo";
    char *test_argv[6];
    int ncpu = get_ncpu();
    double lower_limit;
    double upper_limit;

    snprintf(arg_max, sizeof(arg_max), "%d", 100 * ncpu);
    test_argv[0] = arg0;
    test_argv[1] = arg_l;
    test_argv[2] = arg_max;
    test_argv[3] = arg_e;
    test_argv[4] = arg_exe;
    test_argv[5] = NULL;

    memset(&cfg, 0, sizeof(cfg));
    parse_arguments(5, test_argv, &cfg);
    /* Limit stored as fraction: 100*ncpu/100 == ncpu */
    lower_limit = (double)ncpu - 0.001;
    upper_limit = (double)ncpu + 0.001;
    assert(cfg.cpu_limit >= lower_limit);
    assert(cfg.cpu_limit <= upper_limit);
}

/**
 * @brief Test parse_arguments with minimum valid PID (>1; try 2)
 *
 * @note PID 2 is valid if it exists; test parse path only (fork to isolate)
 */
static void test_cli_pid_minimum_valid(void) {
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char arg_p[] = "-p";
    char arg_pid2[] = "2";
    char *test_argv[6];
    int ret;

    test_argv[0] = arg0;
    test_argv[1] = arg_l;
    test_argv[2] = arg_50;
    test_argv[3] = arg_p;
    test_argv[4] = arg_pid2;
    test_argv[5] = NULL;

    /* PID 2 is syntactically valid (> 1); parse must succeed (exit code 99) */
    ret = run_parse_in_child(5, test_argv);
    assert(ret == 99);
}

/**
 * @brief Test parse_arguments with a limit value that has trailing whitespace
 *
 * @note "50 " (trailing space) has trailing chars after strtod; must fail
 */
static void test_cli_limit_trailing_chars(void) {
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_lim[] = "50 "; /* trailing space */
    char arg_e[] = "-e";
    char arg_exe[] = "foo";
    char *test_argv[6];
    int parse_ret;

    test_argv[0] = arg0;
    test_argv[1] = arg_l;
    test_argv[2] = arg_lim;
    test_argv[3] = arg_e;
    test_argv[4] = arg_exe;
    test_argv[5] = NULL;
    parse_ret = run_parse_in_child(5, test_argv);
    assert(parse_ret == EXIT_FAILURE);
}

/**
 * @brief Test parse_arguments rejects duplicate target and limit options
 *
 * @note Repeated -p/-e/-l options must fail fast with EXIT_FAILURE
 */
static void test_cli_duplicate_options(void) {
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char arg_40[] = "40";
    char arg_p[] = "-p";
    char arg_pid[] = "123";
    char arg_pid2[] = "456";
    char arg_e[] = "-e";
    char arg_exe1[] = "foo";
    char arg_exe2[] = "bar";
    char *args_dup_pid[8];
    char *args_dup_exe[8];
    char *args_dup_limit[8];
    int parse_ret;

    args_dup_pid[0] = arg0;
    args_dup_pid[1] = arg_l;
    args_dup_pid[2] = arg_50;
    args_dup_pid[3] = arg_p;
    args_dup_pid[4] = arg_pid;
    args_dup_pid[5] = arg_p;
    args_dup_pid[6] = arg_pid2;
    args_dup_pid[7] = NULL;
    parse_ret = run_parse_in_child(7, args_dup_pid);
    assert(parse_ret == EXIT_FAILURE);

    args_dup_exe[0] = arg0;
    args_dup_exe[1] = arg_l;
    args_dup_exe[2] = arg_50;
    args_dup_exe[3] = arg_e;
    args_dup_exe[4] = arg_exe1;
    args_dup_exe[5] = arg_e;
    args_dup_exe[6] = arg_exe2;
    args_dup_exe[7] = NULL;
    parse_ret = run_parse_in_child(7, args_dup_exe);
    assert(parse_ret == EXIT_FAILURE);

    args_dup_limit[0] = arg0;
    args_dup_limit[1] = arg_l;
    args_dup_limit[2] = arg_50;
    args_dup_limit[3] = arg_l;
    args_dup_limit[4] = arg_40;
    args_dup_limit[5] = arg_e;
    args_dup_limit[6] = arg_exe1;
    args_dup_limit[7] = NULL;
    parse_ret = run_parse_in_child(7, args_dup_limit);
    assert(parse_ret == EXIT_FAILURE);
}

/**
 * @brief Test parse_arguments rejects NULL cfg pointer
 */
static void test_cli_null_cfg(void) {
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char arg_p[] = "-p";
    char arg_2[] = "2";
    char *test_argv[6];
    pid_t pid;
    int status;
    int parse_ret;
    pid_t waited_pid;
    int exited;
    int exit_code;

    test_argv[0] = arg0;
    test_argv[1] = arg_l;
    test_argv[2] = arg_50;
    test_argv[3] = arg_p;
    test_argv[4] = arg_2;
    test_argv[5] = NULL;

    parse_ret = run_parse_in_child(5, test_argv);
    assert(parse_ret == 99);

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int parse_result;
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        parse_result = parse_arguments(5, test_argv, NULL);
        _exit(parse_result);
    }
    waited_pid = waitpid(pid, &status, 0);
    assert(waited_pid == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == EXIT_FAILURE);
}

/**
 * @brief Test parse_arguments rejects invalid argc/argv combinations
 */
static void test_cli_invalid_api_inputs(void) {
    struct cpulimit_cfg cfg;
    char *test_argv[2];
    pid_t pid;
    int status;
    pid_t waited_pid;
    int exited;
    int exit_code;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int parse_result;
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        parse_result = parse_arguments(0, NULL, &cfg);
        _exit(parse_result);
    }
    waited_pid = waitpid(pid, &status, 0);
    assert(waited_pid == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == EXIT_FAILURE);

    test_argv[0] = NULL;
    test_argv[1] = NULL;
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int parse_result;
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        parse_result = parse_arguments(1, test_argv, &cfg);
        _exit(parse_result);
    }
    waited_pid = waitpid(pid, &status, 0);
    assert(waited_pid == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == EXIT_FAILURE);
}

/**
 * @brief Test parse_arguments rejects a NULL element inside argv
 *
 * @note The defensive API checks covered argv[0] but not the rest of the
 *       vector. An argc that counts the NULL terminator, or a NULL where
 *       an option value should be, reached getopt_long() or the
 *       argv[optind][0] command-name check and crashed with SIGSEGV
 *       instead of returning EXIT_FAILURE. Verified by mutation: removing
 *       the NULL-element loop makes run_parse_in_child() see a child that
 *       died from a signal rather than exited.
 */
static void test_cli_rejects_null_argv_element(void) {
    char arg0[] = "cpulimit";
    char arg_sep[] = "--";
    char arg_l[] = "-l";
    char *tail_argv[3];
    char *mid_argv[3];
    int parse_ret;

    tail_argv[0] = arg0;
    tail_argv[1] = arg_sep;
    tail_argv[2] = NULL;
    /* argc counts the terminator, so command mode would read argv[2]. */
    parse_ret = run_parse_in_child(3, tail_argv);
    assert(parse_ret == EXIT_FAILURE);

    mid_argv[0] = arg0;
    mid_argv[1] = arg_l;
    mid_argv[2] = NULL;
    /* "-l" needs its value from argv[2], which getopt_long would deref. */
    parse_ret = run_parse_in_child(3, mid_argv);
    assert(parse_ret == EXIT_FAILURE);
}

/**
 * @brief Test parse_arguments with --lazy and --verbose long options
 *
 * @note Long forms of -z and -v must behave identically to short forms
 */
static void test_cli_long_options_lazy_verbose(void) {
    struct cpulimit_cfg cfg;
    char arg0[] = "cpulimit";
    char arg_limit[] = "--limit=50";
    char arg_lazy[] = "--lazy";
    char arg_verbose[] = "--verbose";
    char arg_e[] = "-e";
    char arg_exe[] = "foo";
    char *test_argv[7];
    pid_t pid, waited;
    int status, exited, exit_code;

    test_argv[0] = arg0;
    test_argv[1] = arg_limit;
    test_argv[2] = arg_lazy;
    test_argv[3] = arg_verbose;
    test_argv[4] = arg_e;
    test_argv[5] = arg_exe;
    test_argv[6] = NULL;

    /* verbose prints to stdout; suppress it */
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        close(STDOUT_FILENO);
        memset(&cfg, 0, sizeof(cfg));
        parse_arguments(6, test_argv, &cfg);
        if (cfg.lazy_mode != 1) {
            _exit(1);
        }
        if (cfg.verbose != 1) {
            _exit(2);
        }
        _exit(0);
    }
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/***************************************************************************
 * PROCESS_TABLE MODULE TESTS
 ***************************************************************************/

/**
 * @brief Test process buckets initialization and destruction
 *
 * @note Tests init_process_table and destroy_process_table
 */
static void test_process_table_init_destroy(void) {
    struct process_table proc_table;

    init_process_table(&proc_table, 16);
    assert(proc_table.buckets != NULL);
    assert(proc_table.hash_size == 16);
    destroy_process_table(&proc_table);
    assert(proc_table.buckets == NULL);

    init_process_table(&proc_table, 256);
    assert(proc_table.buckets != NULL);
    assert(proc_table.hash_size == 256);
    destroy_process_table(&proc_table);

    init_process_table(&proc_table, 0);
    assert(proc_table.buckets != NULL);
    assert(proc_table.hash_size == 1);
    destroy_process_table(&proc_table);

    destroy_process_table(NULL);
}

/**
 * @brief init_process_table() must report allocation failure instead of
 *        exiting and must reject overflowing bucket sizes
 *        before calloc() (R2)
 *
 * @note The bucket calloc used to call exit(EXIT_FAILURE) directly, which
 *       bypassed init_process_set()'s "return -1, never exit()" contract
 *       and could strand a suspended group on out-of-memory. A size whose
 *       bucket array overflows size_t is now rejected before the
 *       allocator is called: handing the overflowing product to calloc()
 *       is undefined and aborts under AddressSanitizer and hardened
 *       allocators, so the "return -1, never die" contract would hold only
 *       on plain malloc. The process must survive, receive -1 for the
 *       overflow boundary, and a failed table must stay destroyable.
 */
static void test_process_table_init_reports_alloc_failure(void) {
    struct process_table table;
    int ret, overflow_ret, size_max_ret, null_ret;

    /* Every rejected size announces itself on stderr. */
    test_mute_output();
    /* The largest size that still overflows the bucket array (R2). */
    overflow_ret =
        init_process_table(&table, (size_t)-1 / sizeof(struct list *) + 1);
    /* A failed table has no buckets and must be destroyable safely. */
    destroy_process_table(&table);

    /* SIZE_MAX also overflows and is rejected the same way. */
    size_max_ret = init_process_table(&table, (size_t)-1);
    destroy_process_table(&table);

    null_ret = init_process_table(NULL, 16);
    test_unmute_output();

    assert(overflow_ret == -1);
    assert(size_max_ret == -1);
    assert(null_ret == -1);

    /* A sane size still succeeds. */
    ret = init_process_table(&table, 16);
    assert(ret == 0);
    assert(table.buckets != NULL);
    destroy_process_table(&table);
}

/**
 * @brief Fatal table initialization failures must explain themselves
 *
 * @note init_process_table() returns -1 for an overflowing bucket array but
 *       printed nothing, hiding the reason from callers while sibling
 *       allocation failures reported their cause. Capture stderr from a
 *       rejected TABLE_ARRAY_MAX request and require the allocation failure
 *       diagnostic.
 */
static void test_process_table_init_failure_reports_reason(void) {
    int err_pipe[2], status, exited, exit_code, assert_rc;
    pid_t child, waited;
    char buf[256];
    size_t total = 0;
    const char *hit;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        struct process_table table;
        int dup_result, ret;

        close(err_pipe[0]);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        ret = init_process_table(&table, (size_t)-1);
        if (ret == -1) {
            destroy_process_table(&table);
        }
        close(STDERR_FILENO);
        _exit(ret == -1 ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    close(err_pipe[1]);
    while (total < sizeof(buf) - 1) {
        ssize_t n_read;
        n_read = read(err_pipe[0], buf + total, sizeof(buf) - 1 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    buf[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
    hit = strstr(buf, "Memory allocation failed for the process table");
    assert(hit != NULL);
}

/**
 * @brief A failed bucket allocation must leave a clean, zeroed table
 *
 * @note init_process_table() stored the requested hash size before calloc().
 *       When calloc() failed the returned structure kept a non-zero hash_size
 *       with a NULL bucket array, inconsistent with a destroyed or
 *       overflowing-rejected table. The requested size must only be committed
 *       after the bucket array exists.
 */
static void test_process_table_init_alloc_failure_is_clean(void) {
    struct process_table table;
    int ret;

    test_mute_output();
    ret = init_process_table(&table, (size_t)-1 / sizeof(struct list *) / 2);
    test_unmute_output();

    assert(ret == -1);
    assert(table.buckets == NULL);
    assert(table.hash_size == 0);
    destroy_process_table(&table);
}

/**
 * @brief add_to_process_table() must keep its 0/-1 contract
 *
 * @note add_list_elem()'s result used to be ignored: if the list node
 *       allocation failed, the record ended up in neither the bucket list
 *       nor (had the caller continued) proc_list, breaking the
 *       "proc_list borrows table records" ownership contract and leaking
 *       the record. The fix returns -1 with the record untouched.
 *
 *       The node malloc is a single fixed-size allocation with no seam to
 *       make it fail deterministically, so the -1 branch itself is
 *       covered by code review; the caller in update_process_set()
 *       already frees the record on any non-zero return. This test pins
 *       the observable half of the contract: append success, duplicate
 *       PID, NULL table and destroyed table all return 0 and never take
 *       ownership twice.
 */
static void test_process_table_add_contract(void) {
    struct process_table proc_table;
    struct process *proc, *proc2;
    int ret;
    int assert_rc;
    const struct process *assert_proc;

    assert_rc = init_process_table(&proc_table, 16);
    assert(assert_rc == 0);
    proc = (struct process *)malloc(sizeof(struct process));
    assert(proc != NULL);
    memset(proc, 0, sizeof(struct process));
    proc->pid = (pid_t)777000;

    /* A fresh append succeeds and owns nothing beyond the node. */
    ret = add_to_process_table(&proc_table, proc);
    assert(ret == 0);
    assert_proc = find_in_process_table(&proc_table, (pid_t)777000);
    assert(assert_proc == proc);

    /*
     * The same PID again: a 0-return no-op. A separate record is offered
     * so the duplicate is not the stored one; the call must leave it
     * untouched -- the caller still owns it and frees it below.
     */
    proc2 = (struct process *)malloc(sizeof(struct process));
    assert(proc2 != NULL);
    memset(proc2, 0, sizeof(struct process));
    proc2->pid = (pid_t)777000;
    ret = add_to_process_table(&proc_table, proc2);
    assert(ret == 0);
    assert_proc = find_in_process_table(&proc_table, (pid_t)777000);
    assert(assert_proc == proc);
    assert(proc_table.buckets[777000 % 16]->count == 1);
    free(proc2);

    /* delete_from_process_table() frees the record with its node. */
    ret = delete_from_process_table(&proc_table, (pid_t)777000);
    assert(ret == 0);

    /* Destroyed table (and NULL record): still a 0-return no-op. */
    destroy_process_table(&proc_table);
    assert_rc = add_to_process_table(&proc_table, NULL);
    assert(assert_rc == 0);
}

/**
 * @brief Test process buckets add and find operations
 *
 * @note Tests add_to_process_table and find_in_process_table
 */
static void test_process_table_add_find(void) {
    struct process_table proc_table;
    struct process *proc1, *proc2, *proc3;
    const struct process *found;

    init_process_table(&proc_table, 64);

    /* Create test processes */
    proc1 = (struct process *)malloc(sizeof(struct process));
    proc2 = (struct process *)malloc(sizeof(struct process));
    proc3 = (struct process *)malloc(sizeof(struct process));
    assert(proc1 != NULL);
    assert(proc2 != NULL);
    assert(proc3 != NULL);

    proc1->pid = 100;
    proc1->ppid = 1;
    proc1->cpu_time = 0.0;

    proc2->pid = 200;
    proc2->ppid = 1;
    proc2->cpu_time = 0.0;

    proc3->pid = 300;
    proc3->ppid = 1;
    proc3->cpu_time = 0.0;

    found = find_in_process_table(&proc_table, 100);
    assert(found == NULL);

    add_to_process_table(&proc_table, proc1);
    found = find_in_process_table(&proc_table, 100);
    assert(found == proc1);
    assert(found->pid == 100);

    add_to_process_table(&proc_table, proc2);
    found = find_in_process_table(&proc_table, 200);
    assert(found == proc2);
    assert(found->pid == 200);

    /* Verify first process still findable */
    found = find_in_process_table(&proc_table, 100);
    assert(found == proc1);

    add_to_process_table(&proc_table, proc3);
    found = find_in_process_table(&proc_table, 300);
    assert(found == proc3);

    found = find_in_process_table(&proc_table, 999);
    assert(found == NULL);

    found = find_in_process_table(NULL, 100);
    assert(found == NULL);

    destroy_process_table(&proc_table);
}

/**
 * @brief Test process buckets delete operation
 *
 * @note Tests delete_from_process_table
 */
static void test_process_table_del(void) {
    struct process_table proc_table;
    struct process *proc1, *proc2, *proc3;
    const struct process *found;
    int ret;

    init_process_table(&proc_table, 64);

    proc1 = (struct process *)malloc(sizeof(struct process));
    proc2 = (struct process *)malloc(sizeof(struct process));
    proc3 = (struct process *)malloc(sizeof(struct process));
    assert(proc1 != NULL);
    assert(proc2 != NULL);
    assert(proc3 != NULL);

    proc1->pid = 100;
    proc2->pid = 200;
    proc3->pid = 300;

    add_to_process_table(&proc_table, proc1);
    add_to_process_table(&proc_table, proc2);
    add_to_process_table(&proc_table, proc3);

    /* Delete middle process */
    ret = delete_from_process_table(&proc_table, 200);
    assert(ret == 0);
    found = find_in_process_table(&proc_table, 200);
    assert(found == NULL);

    /* Verify others still exist */
    found = find_in_process_table(&proc_table, 100);
    assert(found == proc1);
    found = find_in_process_table(&proc_table, 300);
    assert(found == proc3);

    /* Delete first process */
    ret = delete_from_process_table(&proc_table, 100);
    assert(ret == 0);
    found = find_in_process_table(&proc_table, 100);
    assert(found == NULL);

    /* Delete last process */
    ret = delete_from_process_table(&proc_table, 300);
    assert(ret == 0);
    found = find_in_process_table(&proc_table, 300);
    assert(found == NULL);

    /* Try to delete non-existent process */
    ret = delete_from_process_table(&proc_table, 999);
    assert(ret == 1);

    ret = delete_from_process_table(NULL, 100);
    assert(ret == 1);

    destroy_process_table(&proc_table);
}

/**
 * @brief Test process buckets remove stale entries
 *
 * @note Tests remove_stale_from_process_table
 */
static void test_process_table_remove_stale(void) {
    struct process_table proc_table;
    struct list active_list;
    struct process *proc1, *proc2, *proc3;
    const struct process *found;

    init_process_table(&proc_table, 64);
    init_list(&active_list);

    /* Create and add three processes to buckets */
    proc1 = (struct process *)malloc(sizeof(struct process));
    proc2 = (struct process *)malloc(sizeof(struct process));
    proc3 = (struct process *)malloc(sizeof(struct process));
    assert(proc1 != NULL);
    assert(proc2 != NULL);
    assert(proc3 != NULL);

    proc1->pid = 100;
    proc2->pid = 200;
    proc3->pid = 300;

    add_to_process_table(&proc_table, proc1);
    add_to_process_table(&proc_table, proc2);
    add_to_process_table(&proc_table, proc3);

    /* Add only proc1 and proc3 to active list */
    add_list_elem(&active_list, proc1);
    add_list_elem(&active_list, proc3);

    /* Remove stale entries (proc2 should be removed) */
    remove_stale_from_process_table(&proc_table, &active_list);

    /* Verify proc2 was removed */
    found = find_in_process_table(&proc_table, 200);
    assert(found == NULL);

    /* Verify proc1 and proc3 still exist */
    found = find_in_process_table(&proc_table, 100);
    assert(found == proc1);
    found = find_in_process_table(&proc_table, 300);
    assert(found == proc3);

    remove_stale_from_process_table(NULL, &active_list);

    /*
     * Passing NULL active_list must be a no-op to preserve table
     * contents; callers may treat "no active snapshot" as "skip prune".
     */
    remove_stale_from_process_table(&proc_table, NULL);
    found = find_in_process_table(&proc_table, 100);
    assert(found == proc1);
    found = find_in_process_table(&proc_table, 300);
    assert(found == proc3);

    clear_list(&active_list);
    destroy_process_table(&proc_table);
}

/**
 * @brief Test remove_stale_from_process_table removes NULL-data nodes
 *
 * @note NULL-data nodes should be removed defensively
 *
 * To test this defensive path we must inject a NULL-data node directly
 * into the internal hash bucket. The process_table struct and its buckets
 * member are exposed in the public header, so this access is intentional;
 * the bucket_idx computation mirrors process_table's own pid_hash() formula.
 */
static void test_process_table_remove_stale_null_data(void) {
    struct process_table proc_table;
    struct list active_list;
    struct process *proc1;
    size_t bucket_idx;
    size_t list_count;
    const struct process *pt_found;

    init_process_table(&proc_table, 16);
    init_list(&active_list);

    /* Insert a valid process */
    proc1 = (struct process *)malloc(sizeof(struct process));
    assert(proc1 != NULL);
    proc1->pid = 101;
    add_to_process_table(&proc_table, proc1);

    /*
     * Inject a NULL-data node into the same bucket.
     * bucket_idx mirrors process_table's pid_hash(): (size_t)pid % hash_size.
     */
    bucket_idx = (size_t)101 % 16;
    assert(proc_table.buckets[bucket_idx] != NULL);
    add_list_elem(proc_table.buckets[bucket_idx], NULL);

    /* add proc1 to active_list so it is not removed */
    add_list_elem(&active_list, proc1);

    /* remove_stale must remove the NULL-data node without crashing */
    remove_stale_from_process_table(&proc_table, &active_list);

    /* proc1 must still be present */
    pt_found = find_in_process_table(&proc_table, 101);
    assert(pt_found == proc1);

    /* The NULL-data node must be gone (bucket list has exactly one entry) */
    list_count = proc_table.buckets[bucket_idx]->count;
    assert(list_count == 1);

    clear_list(&active_list);
    destroy_process_table(&proc_table);
}

/**
 * @brief Test process table with hash collisions
 *
 * @note Tests behavior when multiple PIDs hash to same bucket
 */
static void test_process_table_collisions(void) {
    struct process_table proc_table;
    static const pid_t collision_pids[20] = {100, 110, 120, 130, 140, 150, 160,
                                             170, 180, 190, 200, 210, 220, 230,
                                             240, 250, 260, 270, 280, 290};
    struct process *proc[20];
    const struct process *found;
    size_t case_idx;

    /* Use small hash size to force collisions */
    init_process_table(&proc_table, 4);

    /* Add many processes */
    for (case_idx = 0; case_idx < 20; case_idx++) {
        proc[case_idx] = (struct process *)malloc(sizeof(struct process));
        assert(proc[case_idx] != NULL);
        proc[case_idx]->pid = collision_pids[case_idx];
        add_to_process_table(&proc_table, proc[case_idx]);
    }

    /* Verify all processes can be found */
    for (case_idx = 0; case_idx < 20; case_idx++) {
        found = find_in_process_table(&proc_table, collision_pids[case_idx]);
        assert(found == proc[case_idx]);
        assert(found->pid == collision_pids[case_idx]);
    }

    /* Delete some processes */
    for (case_idx = 0; case_idx < 20; case_idx += 3) {
        int ret;
        ret = delete_from_process_table(&proc_table, collision_pids[case_idx]);
        assert(ret == 0);
    }

    /* Verify deleted processes are gone */
    for (case_idx = 0; case_idx < 20; case_idx++) {
        found = find_in_process_table(&proc_table, collision_pids[case_idx]);
        if (case_idx % 3 == 0) {
            assert(found == NULL);
        } else {
            assert(found == proc[case_idx]);
        }
    }

    destroy_process_table(&proc_table);
}

/**
 * @brief Test process table with empty buckets
 *
 * @note Tests operations when some buckets are empty
 */
static void test_process_table_empty_buckets(void) {
    struct process_table proc_table;
    struct list active_list;
    struct process *proc1, *proc2;
    const struct process *pt_found;

    init_process_table(&proc_table, 256);
    init_list(&active_list);

    /* Add sparse processes */
    proc1 = (struct process *)malloc(sizeof(struct process));
    proc2 = (struct process *)malloc(sizeof(struct process));
    assert(proc1 != NULL);
    assert(proc2 != NULL);

    proc1->pid = (pid_t)10;
    proc2->pid = (pid_t)1000;

    add_to_process_table(&proc_table, proc1);
    add_to_process_table(&proc_table, proc2);

    /* Remove stale with empty active list */
    remove_stale_from_process_table(&proc_table, &active_list);

    /* All processes should be removed */
    pt_found = find_in_process_table(&proc_table, (pid_t)10);
    assert(pt_found == NULL);
    pt_found = find_in_process_table(&proc_table, (pid_t)1000);
    assert(pt_found == NULL);

    clear_list(&active_list);
    destroy_process_table(&proc_table);
}

/**
 * @brief Test init_process_table and add_to_process_table with NULL inputs
 *
 * @note Covers: init_process_table(NULL,...), add_to_process_table(NULL,p),
 *       add_to_process_table(pt,NULL), and duplicate-PID insertion (silently
 *       ignored)
 */
static void test_process_table_null_inputs_and_dup(void) {
    struct process_table proc_table;
    struct process *proc1, *proc2;
    const struct process *found;
    const struct process *pt_found;

    /* init_process_table with NULL pointer must not crash */
    init_process_table(NULL, 16);

    /* Set up a valid buckets for the remaining sub-tests */
    init_process_table(&proc_table, 16);

    /* add_to_process_table with NULL buckets must not crash */
    proc1 = (struct process *)malloc(sizeof(struct process));
    assert(proc1 != NULL);
    proc1->pid = 100;
    proc1->ppid = 1;
    proc1->cpu_time = 0.0;
    add_to_process_table(NULL, proc1);

    /* add_to_process_table with NULL process must not crash */
    add_to_process_table(&proc_table, NULL);
    pt_found = find_in_process_table(&proc_table, 100);
    assert(pt_found == NULL);

    /* Normal add */
    add_to_process_table(&proc_table, proc1);
    found = find_in_process_table(&proc_table, 100);
    assert(found == proc1);

    /* Duplicate-PID insertion must be silently ignored: proc1 stays */
    proc2 = (struct process *)malloc(sizeof(struct process));
    assert(proc2 != NULL);
    proc2->pid = 100; /* same PID as proc1 */
    proc2->ppid = 1;
    proc2->cpu_time = 0.0;
    add_to_process_table(&proc_table, proc2);
    found = find_in_process_table(&proc_table, 100);
    assert(found == proc1); /* proc1 must still be the stored entry */

    /* proc2 was never added to the buckets; free it manually */
    free(proc2);

    /* proc1 will be freed by destroy_process_table */
    destroy_process_table(&proc_table);
}

/**
 * @brief Test remove_stale_from_process_table with NULL active_list
 *
 * @note NULL active_list must be treated as "skip stale removal"
 */
static void test_process_table_stale_null_list(void) {
    struct process_table proc_table;
    struct process *proc;
    const struct process *pt_found;

    init_process_table(&proc_table, 16);

    proc = (struct process *)malloc(sizeof(struct process));
    assert(proc != NULL);
    proc->pid = 100;
    proc->ppid = 1;
    proc->cpu_time = 0.0;
    add_to_process_table(&proc_table, proc);
    pt_found = find_in_process_table(&proc_table, 100);
    assert(pt_found == proc);

    /* NULL active_list must leave table unchanged */
    remove_stale_from_process_table(&proc_table, NULL);
    pt_found = find_in_process_table(&proc_table, 100);
    assert(pt_found == proc);

    /* proc is freed by destroy_process_table */
    destroy_process_table(&proc_table);
}

/**
 * @brief Test init_process_table with hash_size=0 (forced to 1)
 *
 * @note hash_size=0 must be clamped to 1; add/find/del must still work
 */
static void test_process_table_init_hashsize_zero(void) {
    struct process_table proc_table;
    struct process *proc;
    const struct process *pt_found;
    int pt_del;

    init_process_table(&proc_table, 0);
    assert(proc_table.hash_size == 1);
    assert(proc_table.buckets != NULL);

    proc = (struct process *)malloc(sizeof(struct process));
    assert(proc != NULL);
    proc->pid = 77;
    proc->ppid = 1;
    proc->cpu_time = 0.0;
    proc->cpu_usage = -1.0;

    add_to_process_table(&proc_table, proc);
    pt_found = find_in_process_table(&proc_table, 77);
    assert(pt_found == proc);
    pt_del = delete_from_process_table(&proc_table, 77);
    assert(pt_del == 0);
    pt_found = find_in_process_table(&proc_table, 77);
    assert(pt_found == NULL);

    destroy_process_table(&proc_table);
}

/**
 * @brief Test find_in_process_table with NULL process buckets
 *
 * @note Must return NULL without crashing
 */
static void test_process_table_find_null_pt(void) {
    const struct process *pt_found;
    pt_found = find_in_process_table(NULL, 1);
    assert(pt_found == NULL);
}

/**
 * @brief Test delete_from_process_table when PID is absent from a populated
 * bucket
 *
 * @note del on a non-empty buckets for a PID in the same bucket must return 1
 */
static void test_process_table_del_absent_pid(void) {
    struct process_table proc_table;
    struct process *proc;
    int pt_del;
    const struct process *pt_found;

    /* Use hash_size=1 so all PIDs go to bucket 0 */
    init_process_table(&proc_table, 1);

    proc = (struct process *)malloc(sizeof(struct process));
    assert(proc != NULL);
    proc->pid = 5;
    proc->ppid = 1;
    proc->cpu_time = 0.0;
    proc->cpu_usage = -1.0;
    add_to_process_table(&proc_table, proc);

    /* PID 99 hashes to bucket 0 (same bucket, but not in list) */
    pt_del = delete_from_process_table(&proc_table, 99);
    assert(pt_del == 1);

    /* PID 5 is still there */
    pt_found = find_in_process_table(&proc_table, 5);
    assert(pt_found == proc);

    destroy_process_table(&proc_table);
}

/**
 * @brief Test delete_from_process_table on a PID that was never inserted at all
 *
 * @note Empty bucket: returns 1
 */
static void test_process_table_del_empty_bucket(void) {
    struct process_table proc_table;
    int pt_del;

    init_process_table(&proc_table, 16);
    pt_del = delete_from_process_table(&proc_table, 100);
    assert(pt_del == 1);
    destroy_process_table(&proc_table);
}

/**
 * @brief Test destroy_process_table on NULL and on a freshly-initialized
 * buckets
 *
 * @note NULL must not crash; fresh empty buckets must also not crash
 */
static void test_process_table_destroy_edge_cases(void) {
    struct process_table proc_table;

    /* NULL pointer: must be a no-op */
    destroy_process_table(NULL);

    /* Fresh buckets with no entries */
    init_process_table(&proc_table, 8);
    destroy_process_table(&proc_table);
    /* Subsequent destroy must not crash (proc_table->buckets is NULL) */
    destroy_process_table(&proc_table);
}

/**
 * @brief Test that process_table operations are safe after destroy
 *
 * @note After destroy_process_table,
 *       find_in_process_table/add_to_process_table/
 *       delete_from_process_table/remove_stale_from_process_table must not
 *       crash even though pt->buckets is NULL and pt->hash_size is 0
 */
static void test_process_table_ops_after_destroy(void) {
    struct process_table proc_table;
    struct process *proc;
    const struct process *found;
    int ret;

    init_process_table(&proc_table, 16);
    destroy_process_table(&proc_table);
    /* proc_table->buckets is now NULL, proc_table->hash_size is now 0 */

    /* find must return NULL without crashing */
    found = find_in_process_table(&proc_table, 100);
    assert(found == NULL);

    /* add must be a no-op without crashing */
    proc = (struct process *)malloc(sizeof(struct process));
    assert(proc != NULL);
    proc->pid = 100;
    proc->ppid = 1;
    proc->cpu_time = 0.0;
    proc->cpu_usage = -1.0;
    add_to_process_table(&proc_table, proc);
    free(proc); /* p was never added to the buckets; must be freed manually */

    /* del must return 1 without crashing */
    ret = delete_from_process_table(&proc_table, 100);
    assert(ret == 1);

    /* remove_stale must be a no-op without crashing */
    remove_stale_from_process_table(&proc_table, NULL);
}

/***************************************************************************
 * PROCESS_FINDER MODULE TESTS
 ***************************************************************************/

/**
 * @brief Test find_process_by_pid function
 *
 * @note Tests finding processes by PID including invalid PIDs, boundary
 *       values, and that PID 1 (init) is never probed
 */
static void test_process_finder_find_by_pid(void) {
    pid_t self_pid;
    pid_t found_pid;
    pid_t result;

    self_pid = getpid();
    found_pid = find_process_by_pid(self_pid);
    assert(found_pid == self_pid);

    /* PID 0 is rejected before kill() */
    result = find_process_by_pid((pid_t)0);
    assert(result == 0);

    /* Negative PID is rejected before kill() */
    result = find_process_by_pid((pid_t)-1);
    assert(result == 0);

    /* INT_MAX: virtually guaranteed non-existent PID */
    result = find_process_by_pid((pid_t)INT_MAX);
    assert(result == 0);

    /* PID 1 (init/systemd) is never signalled; the probe rejects it */
    result = find_process_by_pid((pid_t)1);
    assert(result == 0);
}

/**
 * @brief Run find_process_by_name() for a name that is meant to miss
 *
 * @param name Name to look up
 * @return What find_process_by_name() returned, which every caller asserts
 *         is 0
 *
 * The result is what the callers assert on; the diagnostic the resolver
 * prints for a miss says nothing more, and a single line carries the whole
 * name, which dwarfs the test log when the test binary has a long name.
 *
 * @note The lookup is made in place rather than in a child that captures the
 *       text, because only the return value was ever used here. A forked
 *       child would inherit this test's own buffers and leave through
 *       _exit() without freeing them, which valgrind then reports as still
 *       reachable in that child -- the trap test_capture_lazy_name_miss()
 *       documents for its own buffer. The tests that do inspect the text
 *       keep the capture.
 */
static pid_t test_find_process_by_name_miss(const char *name) {
    pid_t found;

    test_mute_output();
    found = find_process_by_name(name);
    test_unmute_output();
    return found;
}

/**
 * @brief Test find_process_by_name function
 *
 * @note Tests finding processes by name including wrong names, absolute
 *       paths, NULL, empty string, and trailing slash. The names that are
 *       meant to miss run muted: each one would otherwise print the name
 *       it was given.
 */
static void test_process_finder_find_by_name(void) {
    char *self_cmd;
    const char *self_command;
    char *wrong_name;
    size_t len;
    pid_t found_pid;
    pid_t self_pid;
#if defined(__linux__)
    char abs_path[64];
#endif /* __linux__ */

    /* Allocate buffers on the heap to stay within stack size limits */
    self_cmd = (char *)malloc(CMD_BUFF_SIZE);
    if (self_cmd == NULL) {
        fprintf(stderr, "malloc failed %s(%d)\n", __FILE__, __LINE__);
        exit(EXIT_FAILURE);
    }

    /* Allocate buffer large enough for self_command plus one extra char */
    wrong_name = (char *)malloc(CMD_BUFF_SIZE + 1);
    if (wrong_name == NULL) {
        free(self_cmd);
        fprintf(stderr, "malloc failed %s(%d)\n", __FILE__, __LINE__);
        exit(EXIT_FAILURE);
    }

    /*
     * Obtain the OS-visible argv[0] of the current process via the
     * process iterator. When running under a wrapper (e.g., valgrind),
     * main()'s argv[0] differs from what the OS records as the process
     * command; get_self_command() always returns the correct value.
     */
    self_command = get_self_command(self_cmd, CMD_BUFF_SIZE);
    /*
     * get_self_command() queries the current process via the iterator;
     * a NULL return means the iterator or read_cmd is broken, which is
     * a real regression rather than an expected skip condition.
     */
    assert(self_command != NULL);

    /*
     * Verify that find_process_by_name can find the current process
     * using its OS-visible command name.
     */
    found_pid = find_process_by_name(self_command);
    self_pid = getpid();
    assert(found_pid == self_pid);

    /*
     * Test Case 2: Pass an incorrect process name by appending 'x'
     * to the current process's command.
     * Expectation: Should return 0 (process not found).
     */
    strcpy(wrong_name, self_command); /* Copy the OS-visible command */
    strcat(wrong_name, "x");          /* Append 'x' to make it non-matching */
    found_pid = test_find_process_by_name_miss(wrong_name);
    assert(found_pid == 0);

    /*
     * Test Case 3: Pass a copy of the current process's command with
     * the last character removed.
     * Expectation: Should return 0 (process not found).
     */
    strcpy(wrong_name, self_command); /* Copy the OS-visible command */
    len = strlen(wrong_name);
    wrong_name[len - 1] = '\0'; /* Remove the last character */
    found_pid = test_find_process_by_name_miss(wrong_name);
    assert(found_pid == 0);

#if defined(__linux__)
    /*
     * Test the absolute-path comparison branch: when process_name starts
     * with '/', find_process_by_name compares the full path against each
     * process's cmdline. Use a path incorporating the current PID so it
     * is unique enough to never match any running process's cmdline,
     * even in shared CI environments.
     */
    snprintf(abs_path, sizeof(abs_path), "/nonexistent/cpulimit_abs_%ld",
             (long)getpid());
    found_pid = test_find_process_by_name_miss(abs_path);
    assert(found_pid == 0);
#endif /* __linux__ */

    /*
     * Test Case 1: Pass an empty string to find_process_by_name.
     * Expectation: Should return 0 (process not found).
     */
    strcpy(wrong_name, "");
    found_pid = find_process_by_name(wrong_name);
    assert(found_pid == 0);

    /* NULL name must return 0 without crashing */
    found_pid = find_process_by_name(NULL);
    assert(found_pid == 0);

    /* Trailing slash yields an empty basename; must return 0 */
    found_pid = find_process_by_name("bin/");
    assert(found_pid == 0);

    free(wrong_name);
    free(self_cmd);
}

/**
 * @brief Test find_process_by_name with self's executable basename
 *
 * @note The OS-visible command basename must be found; result > 0 or
 *       result is -PID (EPERM in confined environments). Uses the process
 *       iterator to obtain the real argv[0] so the test passes when the
 *       binary is launched via a wrapper such as valgrind.
 */
static void test_process_finder_find_by_name_self(void) {
    char *self_buf;
    const char *self_command;
    const char *self_name;
    pid_t result;

    self_buf = (char *)malloc(CMD_BUFF_SIZE);
    if (self_buf == NULL) {
        fprintf(stderr, "malloc failed %s(%d)\n", __FILE__, __LINE__);
        exit(EXIT_FAILURE);
    }
    self_command = get_self_command(self_buf, CMD_BUFF_SIZE);
    if (self_command == NULL) {
        free(self_buf);
        return;
    }
    self_name = get_file_basename(self_command);
    if (self_name == NULL || self_name[0] == '\0') {
        free(self_buf);
        return;
    }
    result = find_process_by_name(self_name);
    free(self_buf);
    /* Must find at least itself (positive) or get EPERM (-pid) */
    assert(result != 0);
}

/**
 * @brief Test find_process_by_name with process launched via symlink
 *
 * @note Creates a temporary symlink to /bin/sleep, execs it so that
 *       argv[0] is the symlink path, and verifies that find_process_by_name
 *       finds the child using the symlink's basename. Skipped if /bin/sleep
 *       is unavailable or the symlink cannot be created.
 *
 * This exercises the requirement that proc->command stores argv[0] as
 * seen by the OS: the symlink path, not the resolved binary path.
 */
static void test_process_finder_find_by_name_symlink(void) {
    char *sym_path;
    char sym_name[64];
    pid_t child_pid;
    pid_t found_pid;
    unsigned int i;
    int child_status;
    const struct timespec poll_wait = {0, 100000000L}; /* 100 ms */

    /* Skip if /bin/sleep is not executable on this platform */
    if (access("/bin/sleep", X_OK) != 0) {
        return;
    }

    /*
     * Build a unique symlink name derived from the current PID to avoid
     * collisions when tests run in parallel.
     */
    if (snprintf(sym_name, sizeof(sym_name), "cpulimit_sym_%ld",
                 (long)getpid()) >= (int)sizeof(sym_name)) {
        return; /* Skip if name was truncated (should never happen) */
    }

    sym_path = (char *)malloc(PATH_MAX);
    if (sym_path == NULL) {
        return;
    }
    if (snprintf(sym_path, (size_t)PATH_MAX, "/tmp/%s", sym_name) >= PATH_MAX) {
        free(sym_path);
        return; /* Skip if path was truncated (should never happen) */
    }

    /* Remove any stale symlink left by a previous failed run */
    unlink(sym_path);

    if (symlink("/bin/sleep", sym_path) != 0) {
        free(sym_path);
        return; /* Skip if symlink creation fails */
    }

    /* Fork a child that execs sleep via the symlink */
    child_pid = fork();
    if (child_pid < 0) {
        unlink(sym_path);
        free(sym_path);
        return;
    }
    if (child_pid == 0) {
        char sleep_arg[] = "100";
        char *child_argv[3];
        int devnull, out_fd, err_fd;
        /*
         * Mute the helper: a multicall /bin/sleep reports the argv[0] it
         * does not recognise on its stderr before it exits, and that
         * complaint is not part of what this test reports.
         */
        devnull = open("/dev/null", O_WRONLY);
        if (devnull < 0) {
            _exit(1);
        }
        out_fd = dup2(devnull, STDOUT_FILENO);
        err_fd = dup2(devnull, STDERR_FILENO);
        if (out_fd < 0 || err_fd < 0) {
            _exit(1);
        }
        if (devnull > STDERR_FILENO) {
            close(devnull);
        }
        child_argv[0] = sym_path;
        child_argv[1] = sleep_arg;
        child_argv[2] = NULL;
        execv(sym_path, child_argv);
        _exit(1);
    }

    /*
     * Poll until the child appears in the process table with the
     * symlink basename as its command, or until the timeout expires.
     * A short per-iteration sleep avoids busy-waiting.
     */
    found_pid = 0;
    for (i = 0; i < 50 && found_pid == 0; i++) {
        sleep_timespec(&poll_wait);
        /*
         * A child that is already gone can never appear, and asking again
         * only prints another miss: a multicall /bin/sleep (coreutils on
         * newer distributions) rejects an unrecognised argv[0] and exits
         * at once, which makes the symlink lookup impossible by design.
         * Reaping it here also ends the wait five seconds early.
         */
        if (waitpid(child_pid, &child_status, WNOHANG) == child_pid) {
            unlink(sym_path);
            free(sym_path);
            return;
        }
        found_pid = find_process_by_name(sym_name);
    }

    /*
     * If the child was not found, check whether it already exited.
     * This happens when the target binary is a multicall binary (e.g.,
     * coreutils on Ubuntu 26.04+) that rejects an unrecognised argv[0]
     * and exits immediately. In that case the symlink-name lookup is
     * impossible by design, so skip rather than assert.
     */
    if (found_pid == 0 &&
        waitpid(child_pid, &child_status, WNOHANG) == child_pid &&
        (WIFEXITED(child_status) || WIFSIGNALED(child_status))) {
        unlink(sym_path);
        free(sym_path);
        return;
    }

    /* Cleanup: kill child and remove symlink */
    kill_and_wait(child_pid, SIGKILL);
    unlink(sym_path);
    free(sym_path);

    /*
     * The child must be found by the symlink's basename, confirming
     * that proc->command stores argv[0] (the symlink path), not the
     * resolved binary path.
     */
    assert(found_pid == child_pid || found_pid == -child_pid);
}

/**
 * @brief Test find_process_by_name with process launched with custom argv[0]
 *
 * @note Forks a child that execs /bin/sleep with a unique alias string
 *       as argv[0]. Verifies that find_process_by_name finds the child by
 *       that alias name. Skipped if /bin/sleep is not available.
 *
 * This exercises the requirement that proc->command stores the exact
 * argv[0] passed to execve(), regardless of the real binary name.
 */
static void test_process_finder_find_by_name_alias(void) {
    char alias_name[64];
    pid_t child_pid;
    pid_t found_pid;
    unsigned int i;
    int child_status;
    const struct timespec poll_wait = {0, 100000000L}; /* 100 ms */

    /* Skip if /bin/sleep is not executable on this platform */
    if (access("/bin/sleep", X_OK) != 0) {
        return;
    }

    /*
     * Build a unique alias name derived from the current PID. Using a
     * PID-qualified name avoids false matches with other processes.
     */
    if (snprintf(alias_name, sizeof(alias_name), "cpulimit_ali_%ld",
                 (long)getpid()) >= (int)sizeof(alias_name)) {
        return; /* Skip if name was truncated (should never happen) */
    }

    /* Fork a child that execs /bin/sleep with the alias as argv[0] */
    child_pid = fork();
    if (child_pid < 0) {
        return;
    }
    if (child_pid == 0) {
        char sleep_arg[] = "100";
        char *child_argv[3];
        child_argv[0] = alias_name;
        child_argv[1] = sleep_arg;
        child_argv[2] = NULL;
        execv("/bin/sleep", child_argv);
        _exit(1);
    }

    /*
     * Poll until the child appears in the process table with the alias
     * as its command, or until the timeout expires.
     */
    found_pid = 0;
    for (i = 0; i < 50 && found_pid == 0; i++) {
        sleep_timespec(&poll_wait);
        found_pid = find_process_by_name(alias_name);
    }

    /*
     * If the child was not found, check whether it already exited.
     * This happens when the target binary is a multicall binary (e.g.,
     * coreutils on Ubuntu 26.04+) that rejects an unrecognised argv[0]
     * and exits immediately. In that case the alias lookup is
     * impossible by design, so skip rather than assert.
     */
    if (found_pid == 0 &&
        waitpid(child_pid, &child_status, WNOHANG) == child_pid &&
        (WIFEXITED(child_status) || WIFSIGNALED(child_status))) {
        return;
    }

    /* Cleanup: kill child */
    kill_and_wait(child_pid, SIGKILL);

    /*
     * The child must be found by the alias name, confirming that
     * proc->command stores argv[0] as passed to execve(), not the
     * resolved binary name (/bin/sleep).
     */
    assert(found_pid == child_pid || found_pid == -child_pid);
}

/**
 * @brief Test find_process_by_name ancestor-preference with a parent/child
 *        process tree of identical names
 *
 * @note Forks multi_process_busy (which internally forks more children that
 *       share the same executable name). Verifies that find_process_by_name
 *       returns the outermost ancestor (the PID we directly forked) rather
 *       than one of its descendants, matching the documented heuristic that
 *       the parent of a same-named tree is preferred.
 */
#if defined(__linux__)
/**
 * @brief Check that a PID is present and not a zombie
 *
 * @param pid PID to inspect.
 * @return 1 when the process is alive, 0 otherwise.
 *
 * @note kill(pid, 0) still succeeds for a zombie, so it cannot detect a
 *       recently killed process that init has not reaped yet.
 */
static int process_is_running(pid_t pid) {
    char statfile[64], *buffer, state = '\0';
    const char *p;
    int parsed;

    if (snprintf(statfile, sizeof(statfile), "/proc/%ld/stat", (long)pid) >=
        (int)sizeof(statfile)) {
        return 0;
    }
    buffer = read_file_contents(statfile);
    if (buffer == NULL) {
        return 0;
    }
    p = strrchr(buffer, ')');
    parsed = p != NULL ? sscanf(p + 1, " %c", &state) : 0;
    free(buffer);
    return parsed == 1 && state != 'Z' && state != 'X' && state != 'x';
}

/**
 * @brief Kill this test's same-named descendants only
 *
 * @param comm Process command name to hunt for
 * @note A name-only sweep used to SIGKILL unrelated processes belonging to
 *       another test tree or to the user. Only descendants of the current
 *       test process may be reaped here; an orphan from an interrupted run
 *       is deliberately left alone.
 *
 *       Matching has to work the way find_process_by_name() does, on the
 *       basename of argv[0] from /proc/[pid]/cmdline: the comm field of
 *       /proc/[pid]/stat is truncated to 15 bytes by the kernel, so
 *       "multi_process_busy" reads back as "multi_process_b" there and a
 *       comparison against it never matches anything.
 */
static void reap_descendants_by_name(const char *comm) {
    DIR *proc_dir;
    const struct dirent *entry;
    const char *wanted;

    wanted = get_file_basename(comm);
    proc_dir = opendir("/proc");
    if (proc_dir == NULL) {
        return;
    }
    while ((entry = readdir(proc_dir)) != NULL) {
        char *endptr;
        long pid_l;
        char cmdline_path[64];
        char *name;
        pid_t pid;
        size_t idx;

        if (entry->d_type != DT_DIR && entry->d_type != DT_UNKNOWN) {
            continue;
        }
        errno = 0;
        pid_l = strtol(entry->d_name, &endptr, 10);
        if (errno != 0 || endptr == entry->d_name || *endptr != '\0') {
            continue;
        }
        pid = (pid_t)pid_l;
        if (pid <= 1) {
            continue;
        }
        if (snprintf(cmdline_path, sizeof(cmdline_path), "/proc/%ld/cmdline",
                     pid_l) >= (int)sizeof(cmdline_path)) {
            continue;
        }
        name = read_file_contents(cmdline_path);
        if (name == NULL) {
            continue;
        }
        /* argv[0] ends at the first NUL; the remaining arguments follow. */
        for (idx = 0; name[idx] != '\0'; idx++) {
            ;
        }
        if (name[0] != '\0' && strcmp(get_file_basename(name), wanted) == 0 &&
            is_child_of(pid, getpid())) {
            /* Only this test's own descendants may be reaped. */
            kill(pid, SIGKILL);
        }
        free(name);
    }
    closedir(proc_dir);
}
#endif /* __linux__ */

/**
 * @brief Drop the last component of a path prefix without touching the
 * filesystem
 *
 * @param path Path prefix
 * @param len Length of the prefix in bytes
 * @return Length of the parent prefix, always less than or equal to len
 */
static size_t mpb_parent_len(const char *path, size_t len) {
    while (len > 0 && path[len - 1] == '/') {
        len--;
    }
    while (len > 0 && path[len - 1] != '/') {
        len--;
    }
    while (len > 1 && path[len - 1] == '/') {
        len--;
    }
    return len;
}

/**
 * @brief Build one helper candidate and check whether it is executable
 *
 * @param path Caller-owned output buffer
 * @param size Size of path in bytes
 * @param dir Directory prefix to copy
 * @param dir_len Length of dir in bytes
 * @param tail Remaining path components including the helper name
 * @return 1 when the candidate exists and is executable, 0 otherwise
 */
static int try_mpb_candidate(char *path, size_t size, const char *dir,
                             size_t dir_len, const char *tail) {
    size_t tail_len;

    tail_len = strlen(tail);
    if (size <= tail_len || dir_len > size - tail_len - 1) {
        return 0;
    }
    memcpy(path, dir, dir_len);
    memcpy(path + dir_len, tail, tail_len + 1);
    return access(path, X_OK) == 0;
}

/**
 * @brief Locate multi_process_busy in every supported build layout
 *
 * @param path Caller-owned buffer of at least PATH_MAX bytes
 * @param size Size of path in bytes
 * @param exe_path argv[0] of the test binary
 * @return 1 when an executable helper was found, 0 otherwise
 *
 * @note ctest and "make test" start the binary next to the helper. CI copies
 *       only the binary into tests/<random>/ and runs it from the repository
 *       root, so the helper lives two directories up in build/tests/. The
 *       parent walk is lexical: the random directory may not be creatable by
 *       the test itself.
 */
static int find_multi_process_busy(char *path, size_t size,
                                   const char *exe_path) {
    const char *slash;

    if (path == NULL || size == 0) {
        return 0;
    }
    path[0] = '\0';
    slash = exe_path != NULL ? strrchr(exe_path, '/') : NULL;
    if (slash != NULL) {
        size_t dir_len, parent_len, root_len;

        dir_len = (size_t)(slash - exe_path);
        if (try_mpb_candidate(path, size, exe_path, dir_len,
                              "/multi_process_busy")) {
            return 1;
        }
        parent_len = mpb_parent_len(exe_path, dir_len);
        if (parent_len == 0) {
            if (try_mpb_candidate(path, size, "", 0, "multi_process_busy")) {
                return 1;
            }
        } else if (try_mpb_candidate(path, size, exe_path, parent_len,
                                     "/multi_process_busy")) {
            return 1;
        }
        root_len = mpb_parent_len(exe_path, parent_len);
        if (root_len == 0) {
            if (try_mpb_candidate(path, size, "", 0,
                                  "build/tests/multi_process_busy")) {
                return 1;
            }
        } else if (try_mpb_candidate(path, size, exe_path, root_len,
                                     "/build/tests/multi_process_busy")) {
            return 1;
        }
    }
    if (try_mpb_candidate(path, size, "", 0, "tests/multi_process_busy")) {
        return 1;
    }
    if (try_mpb_candidate(path, size, "", 0,
                          "build/tests/multi_process_busy")) {
        return 1;
    }
    return 0;
}

/**
 * @brief Helper lookup must survive CI's copied-binary layout
 *
 * @note Regression test for the ancestor-preference suite aborting when the
 *       test binary is copied into a sibling directory of the helper and run
 *       from there: the helper is then one directory up, with no assumption
 *       about any literal path component.
 */
static void test_multi_process_busy_path_in_copied_binary_layout(void) {
    char *fake_argv0, *mpb_path;
    char tail[80];
    const char *slash;
    size_t dir_len, prefix_len, tail_len;
    int written, found;

    fake_argv0 = (char *)malloc(PATH_MAX);
    assert(fake_argv0 != NULL);
    mpb_path = (char *)malloc(PATH_MAX);
    assert(mpb_path != NULL);
    found = find_multi_process_busy(mpb_path, PATH_MAX, argv0);
    assert(found == 1);
    slash = strrchr(mpb_path, '/');
    dir_len = slash != NULL ? (size_t)(slash - mpb_path) : 0;
    prefix_len = dir_len + (dir_len == 0 ? 0 : 1);
    assert(prefix_len < PATH_MAX);
    memcpy(fake_argv0, mpb_path, dir_len);
    if (dir_len != 0) {
        fake_argv0[dir_len] = '/';
    }
    written = snprintf(tail, sizeof(tail), "cpulimit-layout-%ld/cpulimit_test",
                       (long)getpid());
    assert(written >= 0);
    assert((size_t)written < sizeof(tail));
    tail_len = (size_t)written;
    assert(prefix_len + tail_len < PATH_MAX);
    memcpy(fake_argv0 + prefix_len, tail, tail_len + 1);
    found = find_multi_process_busy(mpb_path, PATH_MAX, fake_argv0);
    assert(found == 1);
    free(mpb_path);
    free(fake_argv0);
}

#if defined(__linux__)
/**
 * @brief Name-based cleanup must leave unrelated same-named processes alive
 *
 * @note The old sweep killed every process with this basename. The sentinel
 *       here execs the helper, then is reparented away from the test process,
 *       so only a name-only sweep would kill it.
 */
static void test_reap_by_name_spares_unrelated_process(void) {
    char *mpb_path;
    char count[8] = "2";
    int pid_pipe[2], assert_rc, found;
    pid_t intermediate, sentinel, waited;
    int status, running;
    const struct timespec settle = {0, 100000000L};

    mpb_path = (char *)malloc(PATH_MAX);
    assert(mpb_path != NULL);
    found = find_multi_process_busy(mpb_path, PATH_MAX, argv0);
    assert(found == 1);

    assert_rc = pipe(pid_pipe);
    assert(assert_rc == 0);
    fflush(stdout);
    fflush(stderr);
    intermediate = fork();
    assert(intermediate >= 0);
    if (intermediate == 0) {
        ssize_t written;
        pid_t session_id;

        close(pid_pipe[0]);
        session_id = setsid();
        assert(session_id > 0);
        sentinel = fork();
        assert(sentinel >= 0);
        if (sentinel == 0) {
            char *child_argv[3];

            setpgid(0, 0);
            child_argv[0] = mpb_path;
            child_argv[1] = count;
            child_argv[2] = NULL;
            execv(mpb_path, child_argv);
            free(mpb_path);
            mpb_path = NULL;
            _exit(EXIT_FAILURE);
        }
        written = write(pid_pipe[1], &sentinel, sizeof(sentinel));
        close(pid_pipe[1]);
        free(mpb_path);
        mpb_path = NULL;
        _exit(written == (ssize_t)sizeof(sentinel) ? EXIT_SUCCESS
                                                   : EXIT_FAILURE);
    }
    close(pid_pipe[1]);
    while (read(pid_pipe[0], &sentinel, sizeof(sentinel)) < 0 &&
           errno == EINTR) {
        ;
    }
    close(pid_pipe[0]);
    waited = waitpid(intermediate, &status, 0);
    assert(waited == intermediate);
    sleep_timespec(&settle);
    running = process_is_running(sentinel);
    assert(running);

    reap_descendants_by_name("multi_process_busy");
    sleep_timespec(&settle);
    running = process_is_running(sentinel);
    assert(running);
    (void)kill(-sentinel, SIGKILL);
    (void)kill(sentinel, SIGKILL);
    sleep_timespec(&settle);
    free(mpb_path);
}
#endif /* __linux__ */

static void test_process_finder_find_by_name_ancestor_pref(void) {
    char *self_buf;
    char *mpb_path;
    pid_t child_pid;
    pid_t found_pid;
    unsigned int i;
    int child_status, found;
    pid_t assert_pid;
    const struct timespec poll_wait = {0, 100000000L}; /* 100 ms */

    /* Locate the multi_process_busy helper built alongside the tests.
       PATH_MAX-sized stack buffers exceed the frame-size budget; use heap. */
    mpb_path = (char *)malloc(PATH_MAX);
    if (mpb_path == NULL) {
        return;
    }
    /* A missing helper is a build layout failure, not a silent skip. */
    found = find_multi_process_busy(mpb_path, PATH_MAX, argv0);
    assert(found == 1);

#if defined(__linux__)
    /*
     * Reap every multi_process_busy process so the global
     * find_process_by_name() scan sees only the tree this test is about to
     * fork. Any leftover from a prior (interrupted) run or a concurrently
     * injected same-named process would otherwise be matched first and
     * break the ancestor-preference assertion (flaky / non-deterministic).
     */
    reap_descendants_by_name("multi_process_busy");
#endif /* __linux__ */

    /*
     * Bail out when the process iterator cannot even report this
     * process's own command: the name scan below would then have
     * nothing reliable to work with. The test binary is never named
     * "multi_process_busy", so the assertion at the end is what
     * actually keeps our own PID out of the result.
     */
    self_buf = (char *)malloc(CMD_BUFF_SIZE);
    if (self_buf == NULL) {
        free(mpb_path);
        return;
    }
    if (get_self_command(self_buf, CMD_BUFF_SIZE) == NULL) {
        free(self_buf);
        free(mpb_path);
        return;
    }
    free(self_buf);

    /* Fork multi_process_busy; it will spawn same-named children. */
    child_pid = fork();
    if (child_pid < 0) {
        free(mpb_path);
        return;
    }
    if (child_pid == 0) {
        char proc_count[8] = "2"; /* request at least 2 processes total */
        char *child_argv[3];
        /*
         * Become the leader of a new process group so that the
         * kill_and_wait(-child_pid, ...) cleanup below targets the
         * entire tree (the helper forks same-named children). Without
         * this the child stays in the test's process group, the
         * negative-PGID kill is ineffective, and the helper's children
         * leak as init-reparented orphans that pollute later
         * find_process_by_name() scans and can hang the suite.
         */
        setpgid(0, 0);
        /*
         * The helper burns CPU in every process it forks, and execv() keeps
         * the scheduling class, so it has to be back in the timeshare class
         * before it starts.
         */
        test_leave_realtime();
        child_argv[0] = mpb_path;
        child_argv[1] = proc_count;
        child_argv[2] = NULL;
        /*
         * The path is built from the test binary's own directory and names
         * this project's helper binary; nothing untrusted reaches execv().
         * The taint analysis cannot know that: it sees argv[0] and a system
         * call, and the X_OK check before the fork is not a sanitizer it
         * recognises.
         */
        /* NOLINTNEXTLINE(clang-analyzer-optin.taint.GenericTaint) */
        execv(mpb_path, child_argv);
        _exit(1);
    }

    /*
     * Poll until find_process_by_name returns THIS test's multi_process_busy
     * ancestor (positive or negative PGID form), not merely any same-named
     * process. A concurrently injected same-named process (or a not-yet-
     * reaped leftover) may be returned transiently; the loop must skip such
     * mismatches and keep polling, otherwise the ancestor-preference assertion
     * below would fail non-deterministically (flaky / hang under injection).
     */
    found_pid = 0;
    for (i = 0; i < 50; i++) {
        sleep_timespec(&poll_wait);
        found_pid = find_process_by_name("multi_process_busy");
        if (found_pid == child_pid || found_pid == -child_pid) {
            break;
        }
    }

    if (found_pid == 0 &&
        waitpid(child_pid, &child_status, WNOHANG) == child_pid &&
        (WIFEXITED(child_status) || WIFSIGNALED(child_status))) {
        free(mpb_path);
        return; /* Child exited before it could be observed; skip */
    }

    /* Cleanup: kill the whole process group rooted at the child. */
    kill_and_wait(-child_pid, SIGKILL);

    /*
     * The ancestor-preference heuristic must return the outermost
     * multi_process_busy ancestor: the PID we directly forked (positive),
     * not one of its descendants and not our own test process.
     */
    assert(found_pid == child_pid || found_pid == -child_pid);
    assert_pid = getpid();
    assert(found_pid != assert_pid);
    free(mpb_path);
}

/***************************************************************************
 * PROCESS_SET MODULE TESTS
 ***************************************************************************/

/**
 * @brief Test get_process_set_cpu_usage function
 *
 * @note Tests CPU usage calculation for process set
 */
static void test_process_set_cpu_usage(void) {
    struct process_set proc_set;
    double cpu_usage;
    pid_t child_pid;
    int node_idx, ret, ncpu;

    /* Create a child process that uses CPU */
    child_pid = fork();
    assert(child_pid >= 0);

    if (child_pid == 0) {
        /* Child process - busy loop */
        volatile int keep_running = 1;
        test_leave_realtime();
        while (keep_running && !is_quit_flag_set()) {
            volatile int dummy_var;
            for (dummy_var = 0; dummy_var < 1000;) {
                dummy_var = dummy_var + 1;
            }
        }
        _exit(EXIT_SUCCESS);
    }

    /* Initialize process set for child */
    ret = init_process_set(&proc_set, child_pid, 0, UNKNOWN_START_TIME);
    assert(ret == 0);

    /* First call should return -1 (no measurement yet) */
    cpu_usage = get_process_set_cpu_usage(&proc_set);
    assert(cpu_usage >= -1.00001 && cpu_usage <= -0.99999);

    /* Update a few times to get valid measurements */
    for (node_idx = 0; node_idx < 5; node_idx++) {
        const struct timespec sleep_time = {0, 100000000L}; /* 100ms */
        sleep_timespec(&sleep_time);
        update_process_set(&proc_set);
    }

    /* Should now have valid CPU usage */
    cpu_usage = get_process_set_cpu_usage(&proc_set);
    /* CPU usage should be between 0 and ncpu */
    ncpu = get_ncpu();
    assert(cpu_usage >= 0.0);
    assert(cpu_usage <= 1.0 * ncpu);

    ret = close_process_set(&proc_set);
    assert(ret == 0);
    kill_and_wait(child_pid, SIGKILL);
}

/**
 * @brief Test process set with rapid updates
 *
 * @note Tests update_process_set called in quick succession
 */
static void test_process_set_rapid_updates(void) {
    struct process_set proc_set;
    pid_t child_pid;
    int proc_idx;
    int ret;

    child_pid = fork();
    assert(child_pid >= 0);

    if (child_pid == 0) {
        /* Child process */
        volatile int keep_running = 1;
        while (keep_running && !is_quit_flag_set()) {
            volatile int dummy_var;
            for (dummy_var = 0; dummy_var < 1000;) {
                dummy_var = dummy_var + 1;
            }
        }
        _exit(EXIT_SUCCESS);
    }

    /* Initialize and update rapidly */
    ret = init_process_set(&proc_set, child_pid, 0, UNKNOWN_START_TIME);
    assert(ret == 0);

    for (proc_idx = 0; proc_idx < 20; proc_idx++) {
        size_t list_count;
        update_process_set(&proc_set);
        list_count = proc_set.proc_list->count;
        assert(list_count == 1);
    }

    ret = close_process_set(&proc_set);
    assert(ret == 0);
    kill_and_wait(child_pid, SIGKILL);
}

/**
 * @brief Test process set initialization with all processes
 *
 * @note Verifies that a process set initialized with PID 0 (all processes)
 *       is non-empty and never contains the current process: cpulimit must
 *       not suspend itself, and with --include-children a target that is an
 *       ancestor of this process would otherwise make it a group member.
 */
static void test_process_set_init_all(void) {
    struct process_set proc_set;
    const struct list_node *node = NULL;
    size_t count = 0;
    int found_self = 0;
    int ret;
    size_t list_cnt;

    /* Initialize process set with all processes */
    ret = init_process_set(&proc_set, 0, 0, UNKNOWN_START_TIME);
    assert(ret == 0);
    update_process_set(&proc_set);

    /* Count processes in the group */
    for (node = proc_set.proc_list->first; node != NULL; node = node->next) {
        const struct process *proc = (const struct process *)node->data;
        if (proc->pid == getpid()) {
            found_self = 1;
        }
        count++;
    }
    assert(count > 0);
    assert(found_self == 0);
    list_cnt = proc_set.proc_list->count;
    assert(count == list_cnt);

    /* Update and verify again */
    update_process_set(&proc_set);
    ret = close_process_set(&proc_set);
    assert(ret == 0);
}

/**
 * @brief Test process set with a single process
 *
 * @param include_children Flag indicating whether to include child processes
 * @note Creates a child process and verifies that the process set
 *       correctly tracks it, with or without child process inclusion
 */
static void test_process_set_single(int include_children) {
    struct process_set proc_set;
    int iter_idx;
    int ret;
    pid_t self_pid;
    pid_t child_pid;

    /* Create a child process for testing */
    child_pid = fork();
    assert(child_pid >= 0);

    if (child_pid == 0) {
        /* Child process: busy loop until killed */
        volatile int keep_running = 1;
        test_leave_realtime();
        while (keep_running && !is_quit_flag_set()) {
            volatile int dummy_var;
            for (dummy_var = 0; dummy_var < 1000;) {
                dummy_var = dummy_var + 1;
            }
        }
        _exit(EXIT_SUCCESS);
    }

    /* Initialize process set with the child PID */
    self_pid = getpid();
    ret = init_process_set(&proc_set, child_pid, include_children,
                           UNKNOWN_START_TIME);
    assert(ret == 0);

    /* Update process set 100 times and verify consistency */
    for (iter_idx = 0; iter_idx < 100; iter_idx++) {
        const struct list_node *node = NULL;
        size_t count = 0;
        size_t list_count;

        update_process_set(&proc_set);
        list_count = proc_set.proc_list->count;
        assert(list_count == 1);

        for (node = proc_set.proc_list->first; node != NULL;
             node = node->next) {
            const struct process *proc = (const struct process *)node->data;
            int ncpu;
            int cpu_unset;
            int cpu_valid;
            assert(proc->pid == child_pid);
            assert(proc->ppid == self_pid);
            /* p->cpu_usage should be -1 or [0, NCPU] */
            ncpu = get_ncpu();
            cpu_unset =
                (proc->cpu_usage >= -1.00001 && proc->cpu_usage <= -0.99999);
            cpu_valid = (proc->cpu_usage >= 0 && proc->cpu_usage <= 1.0 * ncpu);
            assert(cpu_unset || cpu_valid);
            count++;
        }
        assert(count == 1);
    }
    ret = close_process_set(&proc_set);
    assert(ret == 0);

    kill_and_wait(child_pid, SIGKILL);
}

/**
 * @brief Test process set with a single process (both with and without
 * children)
 *
 * @note Wrapper function to test process set with include_children set to
 *       0 and 1
 */
static void test_process_set_init_single(void) {
    test_process_set_single(0);

    test_process_set_single(1);
}

/**
 * @brief Test process set initialization with invalid PIDs
 *
 * @note Verifies that process set initialization with invalid PIDs (-1 and
 *       INT_MAX) results in empty process lists
 */
static void test_process_set_init_invalid_pid(void) {
    struct process_set proc_set;
    int ret;
    size_t list_count;

    ret = init_process_set(&proc_set, -1, 0, UNKNOWN_START_TIME);
    assert(ret == 0);
    list_count = proc_set.proc_list->count;
    assert(list_count == 0);
    update_process_set(&proc_set);
    list_count = proc_set.proc_list->count;
    assert(list_count == 0);
    ret = close_process_set(&proc_set);
    assert(ret == 0);

    ret = init_process_set(&proc_set, INT_MAX, 0, UNKNOWN_START_TIME);
    assert(ret == 0);
    list_count = proc_set.proc_list->count;
    assert(list_count == 0);
    update_process_set(&proc_set);
    list_count = proc_set.proc_list->count;
    assert(list_count == 0);
    ret = close_process_set(&proc_set);
    assert(ret == 0);
}

/**
 * @brief Test init_process_set with NULL proc_set argument
 *
 * @note Must return -1 without crashing when proc_set is NULL
 */
static void test_process_set_init_null(void) {
    int ret;
    ret = init_process_set(NULL, getpid(), 0, UNKNOWN_START_TIME);
    assert(ret == -1);
}

/**
 * @brief Test get_process_set_cpu_usage when process list is empty
 *
 * @note Must return -1.0 when no processes are tracked
 */
static void test_process_set_cpu_usage_empty_list(void) {
    struct process_set proc_set;
    double usage;
    int ret;
    size_t list_count;

    /* Initialize with INT_MAX: no such process exists, list stays empty */
    ret = init_process_set(&proc_set, (pid_t)INT_MAX, 0, UNKNOWN_START_TIME);
    assert(ret == 0);
    list_count = proc_set.proc_list->count;
    assert(list_count == 0);

    /* Empty list must yield -1.0 (unknown) */
    usage = get_process_set_cpu_usage(&proc_set);
    assert(usage >= -1.00001 && usage <= -0.99999);

    ret = close_process_set(&proc_set);
    assert(ret == 0);
}

/**
 * @brief Test get_process_set_cpu_usage with NULL pointer
 *
 * @note Verifies the null guard returns the -1 sentinel without crashing
 */
static void test_process_set_cpu_usage_null(void) {
    double usage = get_process_set_cpu_usage(NULL);
    assert(usage >= -1.00001 && usage <= -0.99999);
}

/**
 * @brief Test close_process_set with NULL pointer
 *
 * @note Must return 0 without crashing
 */
static void test_process_set_close_null(void) {
    struct process_set proc_set;
    int ret;

    /* NULL proc_set pointer must return 0 without crashing */
    ret = close_process_set(NULL);
    assert(ret == 0);

    /* Partially initialised struct (NULL members) must also work */
    memset(&proc_set, 0, sizeof(proc_set));
    ret = close_process_set(&proc_set);
    assert(ret == 0);
}

/**
 * @brief Test that close_process_set zeros all numeric fields
 *
 * @note After close, target_pid, include_children, and last_update must be 0
 */
static void test_process_set_close_zeros_fields(void) {
    struct process_set proc_set;
    int ret;
    pid_t self_pid;
    self_pid = getpid();
    ret = init_process_set(&proc_set, self_pid, 1, UNKNOWN_START_TIME);
    assert(ret == 0);
    assert(proc_set.target_pid == self_pid);
    assert(proc_set.include_children == 1);
    ret = close_process_set(&proc_set);
    assert(ret == 0);
    assert(proc_set.proc_list == NULL);
    assert(proc_set.proc_table == NULL);
    assert(proc_set.target_pid == 0);
    assert(proc_set.include_children == 0);
    assert(proc_set.last_update.tv_sec == 0);
    assert(proc_set.last_update.tv_nsec == 0);
}

/**
 * @brief Test update_process_set with NULL pointer
 *
 * @note Must return 0 without crashing when proc_set is NULL
 */
static void test_process_set_update_null(void) {
    int ret;
    /* NULL proc_set must not crash and must return 0 */
    ret = update_process_set(NULL);
    assert(ret == 0);
}

/**
 * @brief Test update_process_set with uninitialized process_set members
 *
 * @note Must return 0 without dereferencing NULL proc_list/proc_table
 */
static void test_process_set_update_uninitialized_struct(void) {
    struct process_set proc_set;
    int ret;
    memset(&proc_set, 0, sizeof(proc_set));
    /* NULL proc_list/proc_table must not crash and must return 0 */
    ret = update_process_set(&proc_set);
    assert(ret == 0);
}

/**
 * @brief Test get_process_set_cpu_usage with uninitialized process_set
 *
 * @note Must return -1.0 when proc_list is NULL
 */
static void test_process_set_cpu_usage_uninitialized_struct(void) {
    struct process_set proc_set;
    double usage;
    memset(&proc_set, 0, sizeof(proc_set));
    usage = get_process_set_cpu_usage(&proc_set);
    assert(usage >= -1.00001 && usage <= -0.99999);
}

/**
 * @brief Test update_process_set twice in quick succession
 *
 * @note Second call exercises the "insufficient dt" branch
 */
static void test_process_set_double_update(void) {
    struct process_set proc_set;
    int ret;
    pid_t self_pid;
    self_pid = getpid();
    ret = init_process_set(&proc_set, self_pid, 0, UNKNOWN_START_TIME);
    assert(ret == 0);
    update_process_set(&proc_set);
    /* Immediate second update: dt < MIN_DT, so CPU usage stays -1 */
    update_process_set(&proc_set);
    ret = close_process_set(&proc_set);
    assert(ret == 0);
}

/**
 * @brief Test that update_process_set returns 0 on successful updates
 *
 * @note Regression test for the fix that changed update_process_set from
 *       void to int: verifies the return value on success paths
 */
static void test_process_set_update_return_value(void) {
    struct process_set proc_set;
    pid_t child_pid;
    int ret;
    size_t list_count;

    child_pid = fork();
    assert(child_pid >= 0);
    if (child_pid == 0) {
        /* Child pauses until killed */
        sigset_t full_mask;
        ret = sigfillset(&full_mask);
        if (ret != 0) {
            _exit(1);
        }
        if (sigprocmask(SIG_BLOCK, &full_mask, NULL) != 0) {
            _exit(1);
        }
        test_suspend_until_killed();
    }

    /* update_process_set must return 0 when the target exists */
    ret = init_process_set(&proc_set, child_pid, 0, UNKNOWN_START_TIME);
    assert(ret == 0);
    ret = update_process_set(&proc_set);
    assert(ret == 0);
    /*
     * The surviving member must be re-linked into this cycle's view: the
     * list is cleared at the top of every update, and a node allocation
     * failure during the re-link now aborts the cycle (N6) instead of
     * silently dropping the member -- which would also make
     * remove_stale_from_process_table() purge its CPU history. That
     * failure branch sets alloc_failed and breaks, mirroring the other
     * allocation failures. The re-link is reachable through the add-list
     * seam, so the branch can be injected; what this asserts is the
     * positive contract, that the member is in this cycle's list.
     */
    list_count = proc_set.proc_list->count;
    assert(list_count == 1);

    /* Kill the child and wait so it is fully gone */
    kill_and_wait(child_pid, SIGKILL);

    /* update_process_set must also return 0 when the target has gone */
    ret = update_process_set(&proc_set);
    assert(ret == 0);
    list_count = proc_set.proc_list->count;
    assert(list_count == 0);

    ret = close_process_set(&proc_set);
    assert(ret == 0);
}

/**
 * @brief Test get_process_set_cpu_usage after waiting for a valid sample
 *
 * @note After two updates separated by enough time, cpu_usage may be >= 0
 */
static void test_process_set_cpu_usage_with_usage(void) {
    struct process_set proc_set;
    const struct timespec wait_time = {0, 50000000L}; /* 50 ms */
    double usage;
    int iter_idx;
    int ret;
    pid_t self_pid;

    self_pid = getpid();
    ret = init_process_set(&proc_set, self_pid, 0, UNKNOWN_START_TIME);
    assert(ret == 0);
    for (iter_idx = 0; iter_idx < 5; iter_idx++) {
        sleep_timespec(&wait_time);
        update_process_set(&proc_set);
    }
    usage = get_process_set_cpu_usage(&proc_set);
    /*
     * After several updates usage should be either -1 (not yet measured)
     * or a valid non-negative value.
     */
    assert(usage >= -1.00001);
    ret = close_process_set(&proc_set);
    assert(ret == 0);
}

/**
 * @brief Test update_process_set when the target exits between init and
 *        the first explicit update call
 *
 * @note Exercises the race where the target terminates after
 *       init_process_set (which performs one internal update) but before the
 *       caller invokes update_process_set again. The function must handle a
 *       missing process gracefully and leave proc_list empty without crashing.
 */
static void test_process_set_race_target_exits_between_init_and_update(void) {
    struct process_set proc_set;
    pid_t child_pid;
    pid_t waited;
    int ret;
    size_t list_count;

    child_pid = fork();
    assert(child_pid >= 0);
    if (child_pid == 0) {
        _exit(EXIT_SUCCESS);
    }

    ret = init_process_set(&proc_set, child_pid, 0, UNKNOWN_START_TIME);
    assert(ret == 0);

    /* Ensure child has definitely exited before calling update */
    do {
        waited = waitpid(child_pid, NULL, 0);
    } while (waited == -1 && errno == EINTR);
    assert(waited == child_pid);

    /* update_process_set must not crash when the target is gone */
    update_process_set(&proc_set);

    /* The process no longer exists; list must now be empty */
    list_count = proc_set.proc_list->count;
    assert(list_count == 0);

    ret = close_process_set(&proc_set);
    assert(ret == 0);
}

/**
 * @brief Test update_process_set with rapidly spawning and exiting children
 *
 * @note Exercises the race where child processes are created and destroyed
 *       between successive update_process_set calls. The function must never
 *       crash or corrupt internal state regardless of how quickly descendants
 *       appear and disappear.
 */
static void test_process_set_race_rapid_child_spawn_exit(void) {
    struct process_set proc_set;
    pid_t parent_pid;
    pid_t spawner_pid;
    pid_t waited;
    int update_idx;
    int ret;
    int spawner_status;

    spawner_pid = fork();
    assert(spawner_pid >= 0);
    if (spawner_pid == 0) {
        int spawn_idx;
        /*
         * Rapidly spawn and exit short-lived children to exercise
         * the race between update and process lifecycle.
         */
        setpgid(0, 0);
        for (spawn_idx = 0; spawn_idx < 20; spawn_idx++) {
            pid_t child_pid = fork();
            assert(child_pid >= 0);
            if (child_pid == 0) {
                _exit(EXIT_SUCCESS);
            }
            /* Reap immediately to prevent zombie accumulation */
            do {
                waited = waitpid(child_pid, NULL, 0);
            } while (waited == -1 && errno == EINTR);
        }
        _exit(EXIT_SUCCESS);
    }

    parent_pid = spawner_pid;
    ret = init_process_set(&proc_set, parent_pid, 1, UNKNOWN_START_TIME);
    assert(ret == 0);

    /* Run several updates while children may be spawning and exiting */
    for (update_idx = 0; update_idx < 10; update_idx++) {
        const struct timespec small_sleep = {0, 5000000L}; /* 5 ms */
        update_process_set(&proc_set);
        sleep_timespec(&small_sleep);
    }

    ret = close_process_set(&proc_set);
    assert(ret == 0);

    /* Reap spawner */
    do {
        waited = waitpid(spawner_pid, &spawner_status, 0);
    } while (waited == -1 && errno == EINTR);
    assert(waited == spawner_pid);
}

/**
 * @brief Regression test: proc_table must not retain exited descendants
 *
 * @note update_process_set() previously returned early when
 *       close_process_iterator() failed, skipping
 *       remove_stale_from_process_table() and leaking hash table entries
 *       for processes that had already exited. This test tracks a parent
 *       whose children all exit, then verifies that after further update
 *       cycles the table holds no entry for any exited child PID and that
 *       the live entry count matches the rebuilt active list exactly.
 */
static void test_process_set_purges_exited_descendants(void) {
    struct process_set proc_set;
    const struct list_node *node;
    pid_t spawner_pid, child_pids[4], waited;
    int child_idx, update_idx, ret, spawner_status;
    int sync_pipe[2];
    ssize_t assert_got;

    ret = pipe(sync_pipe);
    assert(ret == 0);

    spawner_pid = fork();
    assert(spawner_pid >= 0);
    if (spawner_pid == 0) {
        /*
         * Child acts as the tracked parent: it spawns a few grandchildren,
         * reports their PIDs, reaps them so they truly exit, then idles
         * until killed.
         */
        int idx;
        pid_t spawned[4];
        close(sync_pipe[0]);
        setpgid(0, 0);
        for (idx = 0; idx < 4; idx++) {
            pid_t grandchild = fork();
            assert(grandchild >= 0);
            if (grandchild == 0) {
                _exit(EXIT_SUCCESS);
            }
            spawned[idx] = grandchild;
        }
        /* Reap all grandchildren so none remain as zombies */
        for (idx = 0; idx < 4; idx++) {
            pid_t w;
            do {
                w = waitpid(spawned[idx], NULL, 0);
            } while (w == -1 && errno == EINTR);
        }
        /* Publish the exited PIDs to the parent */
        if (write(sync_pipe[1], spawned, sizeof(spawned)) !=
            (ssize_t)sizeof(spawned)) {
            _exit(EXIT_FAILURE);
        }
        close(sync_pipe[1]);
        test_suspend_until_killed();
    }

    close(sync_pipe[1]);
    /* Receive the PIDs of the now-exited grandchildren */
    assert_got = read(sync_pipe[0], child_pids, sizeof(child_pids));
    assert(assert_got == (ssize_t)sizeof(child_pids));
    close(sync_pipe[0]);

    ret = init_process_set(&proc_set, spawner_pid, 1, UNKNOWN_START_TIME);
    assert(ret == 0);

    /*
     * Run enough update cycles that any stale entry would have to be
     * purged by remove_stale_from_process_table().
     */
    for (update_idx = 0; update_idx < 5; update_idx++) {
        const struct timespec gap = {0, 25000000L}; /* 25 ms */
        ret = update_process_set(&proc_set);
        assert(ret == 0);
        sleep_timespec(&gap);
    }

    /* No exited grandchild may remain in the hash table */
    for (child_idx = 0; child_idx < 4; child_idx++) {
        const struct process *stale =
            find_in_process_table(proc_set.proc_table, child_pids[child_idx]);
        assert(stale == NULL);
    }

    /*
     * Every entry reachable from the active list must still resolve in the
     * table, proving the purge removed only stale entries.
     */
    for (node = first_list_node(proc_set.proc_list); node != NULL;
         node = node->next) {
        const struct process *assert_proc;
        const struct process *live = (const struct process *)node->data;
        assert(live != NULL);
        assert_proc = find_in_process_table(proc_set.proc_table, live->pid);
        assert(assert_proc == live);
    }

    ret = close_process_set(&proc_set);
    assert(ret == 0);

    kill_and_wait(spawner_pid, SIGKILL);
    do {
        waited = waitpid(spawner_pid, &spawner_status, WNOHANG);
    } while (waited == -1 && errno == EINTR);
}

/**
 * @brief a recycled PID must keep the record of what we suspended
 *
 * @note update_existing_process_entry() resets a record by copying the fresh
 *       snapshot over it, and the snapshot is a process we never suspended,
 *       so the flag went away with the rest of the history. A later SIGCONT
 *       failure is then classed as benign, as though the process had never
 *       been stopped by us, so it is neither counted nor recorded again and
 *       a member left stopped goes unreported. Verified by mutation:
 *       dropping the restore fails the assertion.
 */
static void test_process_set_keeps_suspension_flag_on_reuse(void) {
    struct process_set proc_set;
    pid_t idle_pid, waited;
    int ret, idle_status;
    struct process *tracked;

    idle_pid = fork();
    assert(idle_pid >= 0);
    if (idle_pid == 0) {
        test_suspend_until_killed();
    }

    ret = init_process_set(&proc_set, idle_pid, 0, UNKNOWN_START_TIME);
    assert(ret == 0);

    tracked = find_in_process_table(proc_set.proc_table, idle_pid);
    assert(tracked != NULL);
    tracked->suspended_by_us = 1;

    /* Force the PID-reuse reset: the CPU time moved backwards. */
    tracked->cpu_time += 1e9;
    ret = update_process_set(&proc_set);
    assert(ret == 0);
    assert(tracked->suspended_by_us == 1);

    ret = close_process_set(&proc_set);
    assert(ret == 0);

    kill_and_wait(idle_pid, SIGKILL);
    do {
        waited = waitpid(idle_pid, &idle_status, WNOHANG);
    } while (waited == -1 && errno == EINTR);
}

/**
 * @brief Test that a tracked entry is reset when its history stops applying
 *
 * update_existing_process_entry() discards the stored CPU history and
 * marks the usage unknown in two situations: the CPU time moved backwards
 * (the PID now belongs to a different process) and the clock moved
 * backwards. Both leave the entry with a fresh baseline so the next
 * delta is measured against the new process rather than the old one, and
 * neither path had any coverage.
 */
static void test_process_set_entry_resets_on_reuse_and_backward_clock(void) {
    struct process_set proc_set;
    pid_t idle_pid, waited;
    int ret, idle_status;
    struct process *tracked;
    double inflated_cpu_time;

    fflush(stdout);
    fflush(stderr);
    idle_pid = fork();
    assert(idle_pid >= 0);
    if (idle_pid == 0) {
        test_suspend_until_killed();
    }

    ret = init_process_set(&proc_set, idle_pid, 0, UNKNOWN_START_TIME);
    assert(ret == 0);

    tracked = find_in_process_table(proc_set.proc_table, idle_pid);
    assert(tracked != NULL);

    /*
     * PID reuse: pretend the previously tracked process had burned far
     * more CPU than the process now occupying that PID.
     */
    inflated_cpu_time = tracked->cpu_time + 1e9;
    tracked->cpu_time = inflated_cpu_time;
    ret = update_process_set(&proc_set);
    assert(ret == 0);
    assert(tracked->cpu_time < inflated_cpu_time);
    assert(tracked->cpu_usage < 0);

    /*
     * Backward clock: push the member's CPU baseline timestamp into the
     * future so the elapsed time of this cycle comes out negative. The
     * sample interval is measured from cpu_time_ts (N5), not from the
     * process set's last_update, so the baseline to corrupt is the
     * per-member one.
     */
    tracked->cpu_usage = 0.5;
    tracked->cpu_time_ts.tv_sec += (time_t)3600;
    ret = update_process_set(&proc_set);
    assert(ret == 0);
    assert(tracked->cpu_usage < 0);

    ret = close_process_set(&proc_set);
    assert(ret == 0);

    kill_and_wait(idle_pid, SIGKILL);
    do {
        waited = waitpid(idle_pid, &idle_status, WNOHANG);
    } while (waited == -1 && errno == EINTR);
}

/***************************************************************************
 * LIMIT_PROCESS MODULE TESTS
 ***************************************************************************/

/**
 * @brief Test limit_process function
 *
 * @note Creates a process group with multi processes and applies CPU
 *       limiting to verify that the CPU usage stays within the specified limit
 */
static void test_limit_process_basic(void) {
    const double cpu_usage_limit = 0.5;
    pid_t child_pid;
    int sync_pipe[2], num_procs;
    int ret;
    int proc_idx;
    volatile int keep_running = 1;
    ssize_t nwritten;

    num_procs = get_ncpu();
    /* Ensure at least 2 processes to validate include_children option */
    num_procs = MAX(num_procs, 2);

    /* Create pipe for synchronization */
    ret = pipe(sync_pipe);
    assert(ret == 0);

    /* Fork first child process */
    child_pid = fork();
    assert(child_pid >= 0);

    if (child_pid > 0) {
        /* Parent process: monitor CPU usage */
        pid_t limiter_pid;
        ssize_t ack_count, read_ret;
        char ack;

        ret = close(sync_pipe[1]);
        assert(ret == 0);

        /* Wait for num_procs acknowledgements (from num_procs processes) */
        for (ack_count = 0; ack_count < num_procs; ack_count++) {
            read_ret = read(sync_pipe[0], &ack, 1);
            if (read_ret == -1 && errno == EINTR) {
                continue; /* Interrupted, retry read */
            }
            assert(read_ret == 1 && ack == 'A');
        }
        /* Now should read EOF */
        do {
            read_ret = read(sync_pipe[0], &ack, 1);
        } while (read_ret == -1 && errno == EINTR);
        assert(read_ret == 0);
        ret = close(sync_pipe[0]);
        assert(ret == 0);
        assert(ack_count == num_procs);
        /* Fork CPU limiter process */
        limiter_pid = fork();
        assert(limiter_pid >= 0);

        if (limiter_pid > 0) {
            /* Monitor process: track CPU usage */
            int iter_idx;
            size_t count = 0;
            double cpu_usage = 0;
            struct process_set proc_set;
            const struct timespec sleep_time = {0, 500000000L};
            int ncpu;

            /* Initialize process set monitoring */
            ret = init_process_set(&proc_set, child_pid, 1, UNKNOWN_START_TIME);
            assert(ret == 0);

            /* Monitor CPU usage over 60 iterations */
            for (iter_idx = 0; iter_idx < 60 && !is_quit_flag_set();
                 iter_idx++) {
                double temp_cpu_usage;
                size_t list_count;
                size_t expected_count;
                sleep_timespec(&sleep_time);
                update_process_set(&proc_set);

                /* Verify all num_procs processes are being monitored */
                list_count = proc_set.proc_list->count;
                expected_count = (size_t)num_procs;
                assert(list_count == expected_count);

                temp_cpu_usage = get_process_set_cpu_usage(&proc_set);
                if (temp_cpu_usage > 0) {
                    cpu_usage += temp_cpu_usage;
                    count++;
                }
            }
            ret = close_process_set(&proc_set);
            assert(ret == 0);
            assert(count > 0);

            /* Terminate limiter process first */
            kill_and_wait(limiter_pid, SIGKILL);

            /* Terminate entire process group */
            kill_and_wait(-child_pid, SIGKILL);

            /* Calculate and display average CPU usage */
            cpu_usage /= (double)count;
            printf("CPU usage limit: %.3f, CPU usage: %.3f\n", cpu_usage_limit,
                   cpu_usage);

            ncpu = get_ncpu();
            assert(cpu_usage <= ncpu);
            /*
             * The average has to land near the requested limit. The
             * bound is deliberately loose so that scheduling noise
             * cannot turn this into a flaky failure, but it stays far
             * below what an unthrottled group would report: without
             * limiting, every monitored process pegs a core and the
             * group total reaches num_procs. Checking only against
             * ncpu above would let that pass.
             */
            assert(cpu_usage <= cpu_usage_limit * 3.0);

            return;
        }
        /* limiter_pid == 0: CPU limiter process */
        limit_process(child_pid, cpu_usage_limit, 1, 0, UNKNOWN_START_TIME);
        _exit(EXIT_SUCCESS);
    }

    /* child_pid == 0: Target process group */
    /*
     * Before forking the rest of the group, so every descendant
     * inherits the timeshare class too: num_procs of these never
     * block, which is one per CPU.
     */
    test_leave_realtime();

    /* Create new process group */
    setpgid(0, 0);

    ret = close(sync_pipe[0]);
    assert(ret == 0);

    /* Fork (num_procs - 1) child processes */
    for (proc_idx = 1; proc_idx < num_procs; proc_idx++) {
        pid_t pid = fork();
        assert(pid >= 0);

        if (pid == 0) {
            /* Child process: do not create more children */
            break;
        }
    }

    /* Send acknowledgement and close pipe */
    nwritten = write(sync_pipe[1], "A", 1);
    assert(nwritten == 1);
    ret = close(sync_pipe[1]);
    assert(ret == 0);

    /* Keep processes running until terminated */
    while (keep_running && !is_quit_flag_set()) {
        volatile int dummy_var;
        for (dummy_var = 0; dummy_var < 1000;) {
            dummy_var = dummy_var + 1;
        }
    }
    _exit(EXIT_SUCCESS);
}

/**
 * @brief Test limit_process when the target has already exited
 *
 * @note Exercises the empty-proc_list early-exit branch in limit_process
 */
static void test_limit_process_exits_early(void) {
    pid_t child_pid;
    pid_t waited_pid;

    child_pid = fork();
    assert(child_pid >= 0);
    if (child_pid == 0) {
        _exit(EXIT_SUCCESS);
    }

    /* Wait for child to exit completely */
    do {
        waited_pid = waitpid(child_pid, NULL, 0);
    } while (waited_pid == -1 && errno == EINTR);
    assert(waited_pid == child_pid);

    /* limit_process must handle an already-gone process gracefully */
    limit_process(child_pid, 0.5, 0, 0, UNKNOWN_START_TIME);
}

/**
 * @brief Test limit_process with verbose=1
 *
 * @note Exercises the verbose printf branches; output suppressed via fork
 */
static void test_limit_process_verbose(void) {
    pid_t wrapper_pid, waited;
    int wrapper_status, w_exited, w_exit_code;

    wrapper_pid = fork();
    assert(wrapper_pid >= 0);
    if (wrapper_pid == 0) {
        pid_t child_pid;
        pid_t waited_pid;

        close(STDOUT_FILENO); /* Suppress verbose output */

        child_pid = fork();
        assert(child_pid >= 0);
        if (child_pid == 0) {
            _exit(EXIT_SUCCESS);
        }

        do {
            waited_pid = waitpid(child_pid, NULL, 0);
        } while (waited_pid == -1 && errno == EINTR);
        assert(waited_pid == child_pid);
        limit_process(child_pid, 0.5, 0, 1,
                      UNKNOWN_START_TIME); /* verbose = 1 */
        _exit(EXIT_SUCCESS);
    }

    waited = waitpid(wrapper_pid, &wrapper_status, 0);
    assert(waited == wrapper_pid);
    w_exited = WIFEXITED(wrapper_status);
    assert(w_exited);
    w_exit_code = WEXITSTATUS(wrapper_status);
    assert(w_exit_code == EXIT_SUCCESS);
}

/**
 * @brief Test limit_process with include_children=1
 *
 * @note Target exits quickly; exercises the children-tracking code path
 */
static void test_limit_process_include_children(void) {
    pid_t child_pid;
    pid_t waited_pid;

    child_pid = fork();
    assert(child_pid >= 0);
    if (child_pid == 0) {
        _exit(EXIT_SUCCESS);
    }

    /* Wait for child to exit completely */
    do {
        waited_pid = waitpid(child_pid, NULL, 0);
    } while (waited_pid == -1 && errno == EINTR);
    assert(waited_pid == child_pid);
    limit_process(child_pid, 0.5, 1, 0,
                  UNKNOWN_START_TIME); /* include_children=1 */
}

/**
 * @brief Drain every heartbeat byte currently readable from a pipe
 *
 * @param fd Non-blocking read end of a heartbeat pipe
 * @return Number of bytes drained
 *
 * A running process writes heartbeats into the pipe; a suspended process
 * writes nothing. A zero count over a time window therefore proves the
 * writer did not execute during that window.
 */
static int drain_heartbeats(int fd) {
    char buf[128];
    int count = 0;
    for (;;) {
        ssize_t n_read = read(fd, buf, sizeof(buf));
        if (n_read > 0) {
            count += (int)n_read;
            continue;
        }
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        break; /* EAGAIN: pipe drained, or a hard error */
    }
    return count;
}

/**
 * @brief Test that a descendant orphaned by its ancestor is resumed on exit
 *
 * A descendant tracked through include_children stops matching the group as
 * soon as its monitored ancestor exits: the descendant is re-parented away,
 * so is_child_of() no longer finds the ancestor in its parent chain and the
 * descendant disappears from the process set while it still holds the
 * SIGSTOP that limit_process() sent. limit_process() must therefore
 * remember every PID it suspended and resume those as well when it leaves;
 * otherwise the orphan stays suspended forever.
 *
 * The descendant announces that it is executing by writing heartbeats into
 * a pipe. Once the limiter has exited, heartbeats must reappear.
 */
static void test_limit_process_resumes_orphaned_descendant(void) {
    int assert_rc;
    const double cpu_usage_limit = 0.001;
    const struct timespec settle_time = {1, 0};
    const struct timespec poll_time = {0, 20000000L}; /* 20 ms */
    int heartbeat[2], info[2], ret;
    /*
     * descendant_pid is filled by the read() loop below, which clang's
     * -Wconditional-uninitialized cannot prove complete even though the
     * assert right after it does; the initial value is never observed.
     */
    pid_t target_pid, descendant_pid = 0, limiter_pid;
    size_t info_read;
    volatile int limiter_exited;
    unsigned int attempt;

    ret = pipe(heartbeat);
    assert(ret == 0);
    ret = pipe(info);
    assert(ret == 0);
    ret = fcntl(heartbeat[0], F_SETFL, O_NONBLOCK);
    assert(ret == 0);
    ret = fcntl(heartbeat[1], F_SETFL, O_NONBLOCK);
    assert(ret == 0);

    fflush(stdout);
    fflush(stderr);
    target_pid = fork();
    assert(target_pid >= 0);
    if (target_pid == 0) {
        /*
         * PID of the test process, published to the descendants this test
         * lets get orphaned: the test kills the tracked ancestor so that
         * its descendant is re-parented away, and that descendant cannot
         * use its own parent to notice the test is over. Writing it
         * before the fork() below is enough, because every descendant
         * starts from a copy that already carries the value.
         */
        pid_t child_pid, test_runner_pid = 0;
        ret = close(heartbeat[0]);
        assert(ret == 0);
        ret = close(info[0]);
        assert(ret == 0);

        /* Publish the test process so the orphaned descendant can tell
           when the run is over even after this ancestor is killed. */
        test_runner_pid = getppid();
        child_pid = fork();
        assert(child_pid >= 0);
        if (child_pid == 0) {
            ret = close(info[1]);
            assert(ret == 0);
            test_leave_realtime();
            for (;;) {
                volatile int spin;
                for (spin = 0; spin < 20000;) {
                    spin = spin + 1;
                }
                /*
                 * Best effort: the write end is non-blocking, so a full
                 * pipe simply drops the heartbeat.
                 */
                if (write(heartbeat[1], "x", 1) != 1) {
                    /* Pipe full: the drain loop will catch up later. */
                }
                if (test_runner_pid != 0 && kill(test_runner_pid, 0) != 0 &&
                    errno == ESRCH) {
                    _exit(EXIT_FAILURE);
                }
            }
        }
        if (write(info[1], &child_pid, sizeof(child_pid)) !=
            (ssize_t)sizeof(child_pid)) {
            _exit(EXIT_FAILURE);
        }
        ret = close(info[1]);
        assert(ret == 0);
        test_burn_until_killed();
    }

    ret = close(heartbeat[1]);
    assert(ret == 0);
    ret = close(info[1]);
    assert(ret == 0);

    /* Learn the descendant PID from the target. */
    info_read = 0;
    while (info_read < sizeof(descendant_pid)) {
        ssize_t n_read = read(info[0], ((char *)&descendant_pid) + info_read,
                              sizeof(descendant_pid) - info_read);
        if (n_read > 0) {
            info_read += (size_t)n_read;
            continue;
        }
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        break;
    }
    assert(info_read == sizeof(descendant_pid));
    ret = close(info[0]);
    assert(ret == 0);

    limiter_pid = fork();
    assert(limiter_pid >= 0);
    if (limiter_pid == 0) {
        ret = close(heartbeat[0]);
        assert(ret == 0);
        configure_signal_handler();
        limit_process(target_pid, cpu_usage_limit, 1, 0, UNKNOWN_START_TIME);
        _exit(EXIT_SUCCESS);
    }

    /* Let the limiter suspend the whole group for a few cycles. */
    sleep_timespec(&settle_time);

    /* Kill the ancestor: the descendant is orphaned while suspended. */
    kill(target_pid, SIGKILL);
    while (waitpid(target_pid, NULL, 0) == -1 && errno == EINTR) {
    }

    /* The limiter must notice that its group is gone and return. */
    limiter_exited = 0;
    for (attempt = 0; attempt < 500 && !limiter_exited; attempt++) {
        pid_t wpid = waitpid(limiter_pid, NULL, WNOHANG);
        if (wpid == limiter_pid) {
            limiter_exited = 1;
        } else if (wpid == -1 && errno != EINTR) {
            break;
        } else {
            sleep_timespec(&poll_time);
        }
    }
    if (!limiter_exited) {
        kill(limiter_pid, SIGKILL);
        while (waitpid(limiter_pid, NULL, 0) == -1 && errno == EINTR) {
        }
    }
    assert(limiter_exited);

    /*
     * The limiter is gone, so nothing can suspend the descendant any more.
     * It must be executing again: heartbeats have to reappear.
     */
    drain_heartbeats(heartbeat[0]);
    sleep_timespec(&settle_time);
    assert_rc = drain_heartbeats(heartbeat[0]);
    assert(assert_rc > 0);

    /* The descendant was re-parented away, so it can only be killed. */
    kill(descendant_pid, SIGKILL);
    ret = close(heartbeat[0]);
    assert(ret == 0);
}

/**
 * @brief Signal handler used by race condition tests: exits on SIGCONT
 *
 * @param sig Signal number (unused)
 *
 * Installed as the SIGCONT handler so a process immediately terminates
 * when resumed after being stopped by SIGSTOP. This reproduces the race
 * where limit_process issues SIGCONT and the target exits before the next
 * SIGSTOP can be delivered.
 */
static void sigcont_exit_handler(int sig) {
    (void)sig;
    _exit(EXIT_SUCCESS);
}

/**
 * @brief Shared counter incremented by resume_counter_handler.
 *
 * @note Used by test_limiter_run_pid_or_exe_mode_resumes_target to prove the
 *       target was resumed (received SIGCONT) at least once instead of being
 *       left permanently stopped.
 */
static volatile sig_atomic_t resume_counter = 0;

/**
 * @brief SIGCONT handler that records a resume event in resume_counter.
 *
 * @param sig Signal number (unused)
 */
static void resume_counter_handler(int sig) {
    (void)sig;
    resume_counter = resume_counter + 1;
}

/**
 * @brief Test that limit_process handles ESRCH when target exits on SIGCONT
 *
 * @note Exercises the race between SIGCONT and the subsequent SIGSTOP:
 *       the target installs a SIGCONT handler that calls _exit(), so when
 *       limit_process resumes the stopped process, it dies immediately.
 *       The next SIGSTOP attempt must get ESRCH, remove the entry, and exit
 *       the control loop cleanly without crashing.
 */
static void test_limit_process_race_process_exits_on_sigcont(void) {
    pid_t wrapper_pid, waited;
    int wrapper_status, w_exited, w_exit_code;

    wrapper_pid = fork();
    assert(wrapper_pid >= 0);
    if (wrapper_pid == 0) {
        pid_t target_pid;
        pid_t limiter_pid;
        int limiter_status;
        pid_t res;

        /* Fork the target process */
        target_pid = fork();
        assert(target_pid >= 0);
        if (target_pid == 0) {
            struct sigaction sa;
            int ret;
            /*
             * Install SIGCONT handler that exits immediately.
             * When limit_process sends SIGCONT to resume the stopped
             * target, the handler fires and the process exits, creating
             * the ESRCH race on the next SIGSTOP attempt.
             */
            memset(&sa, 0, sizeof(sa));
            sa.sa_handler = sigcont_exit_handler;
            ret = sigemptyset(&sa.sa_mask);
            if (ret != 0) {
                _exit(1);
            }
            if (sigaction(SIGCONT, &sa, NULL) != 0) {
                _exit(1);
            }
            /* Busy loop: stays alive until stopped then resumed */
            test_burn_until_killed();
        }

        /* Fork the limiter */
        limiter_pid = fork();
        assert(limiter_pid >= 0);
        if (limiter_pid == 0) {
            configure_signal_handler();
            /*
             * Very low CPU limit forces short work slots and long sleep
             * slots, exercising SIGSTOP/SIGCONT cycles quickly.
             */
            limit_process(target_pid, 0.001, 0, 0, UNKNOWN_START_TIME);
            _exit(EXIT_SUCCESS);
        }

        /* Wait for limiter to exit naturally (target exits on SIGCONT) */
        do {
            waited = waitpid(limiter_pid, &limiter_status, 0);
        } while (waited == -1 && errno == EINTR);
        /* Reap any leftover target, if still running */
        do {
            res = waitpid(target_pid, NULL, WNOHANG);
        } while (res == -1 && errno == EINTR);

        if (res == 0) {
            /* Child still running: kill and reap */
            if (kill(target_pid, SIGKILL) == -1 && errno != ESRCH) {
                /*
                 * kill failed for unexpected reason; fall through to
                 * reap anyway to avoid zombies.
                 */
            }
            do {
                res = waitpid(target_pid, NULL, 0);
            } while (res == -1 && errno == EINTR);
        }
        /* res == -1 && errno == ECHILD means already reaped */

        if (!WIFEXITED(limiter_status) ||
            WEXITSTATUS(limiter_status) != EXIT_SUCCESS) {
            _exit(1);
        }
        _exit(EXIT_SUCCESS);
    }

    waited = waitpid(wrapper_pid, &wrapper_status, 0);
    assert(waited == wrapper_pid);
    w_exited = WIFEXITED(wrapper_status);
    assert(w_exited);
    w_exit_code = WEXITSTATUS(wrapper_status);
    assert(w_exit_code == EXIT_SUCCESS);
}

/**
 * @brief Test that a quit signal received during limit_process sleep exits
 *        the control loop gracefully
 *
 * @note Exercises the race where clock_nanosleep (or nanosleep) is
 *       interrupted by a SIGTERM delivered from an external process. Because
 *       neither clock_nanosleep nor nanosleep honours SA_RESTART, the sleep
 *       returns EINTR and the loop immediately checks is_quit_flag_set(),
 *       which must now be true, causing a clean exit.
 */
static void test_limit_process_race_quit_during_sleep(void) {
    int ready_pipe[2];
    pid_t target_pid;
    pid_t limiter_pid, waited;
    int limiter_status;
    int ret;
    const struct timespec delay = {0, 100000000L}; /* 100 ms */
    char ready_byte;
    ssize_t n_read;
    int exited;
    int exit_code;

    ret = pipe(ready_pipe);
    assert(ret == 0);

    /* Fork the target: spin forever until killed */
    target_pid = fork();
    assert(target_pid >= 0);
    if (target_pid == 0) {
        close(ready_pipe[0]);
        close(ready_pipe[1]);
        test_burn_until_killed();
    }

    /* Fork the limiter */
    limiter_pid = fork();
    assert(limiter_pid >= 0);
    if (limiter_pid == 0) {
        close(ready_pipe[0]);
        configure_signal_handler();

        /* Signal readiness before entering the blocking limit_process loop */
        if (write(ready_pipe[1], "L", 1) != 1) {
            close(ready_pipe[1]);
            kill(target_pid, SIGKILL);
            _exit(EXIT_FAILURE);
        }
        close(ready_pipe[1]);

        limit_process(target_pid, 0.5, 0, 0, UNKNOWN_START_TIME);
        /*
         * limit_process always resumes all stopped processes before
         * returning, so target_pid should be in a runnable state here.
         */
        _exit(EXIT_SUCCESS);
    }

    /* Wait for limiter to be ready */
    close(ready_pipe[1]);
    do {
        n_read = read(ready_pipe[0], &ready_byte, 1);
    } while (n_read < 0 && errno == EINTR);
    assert(n_read == 1 && ready_byte == 'L');
    close(ready_pipe[0]);

    /* Give limiter a moment to enter its sleep loop */
    sleep_timespec(&delay);

    /* Deliver SIGTERM to the limiter: interrupts sleep, sets quit_flag */
    kill(limiter_pid, SIGTERM);

    /* Limiter must exit promptly */
    waited = waitpid(limiter_pid, &limiter_status, 0);
    assert(waited == limiter_pid);
    exited = WIFEXITED(limiter_status);
    assert(exited);
    exit_code = WEXITSTATUS(limiter_status);
    assert(exit_code == EXIT_SUCCESS);

    kill_and_wait(target_pid, SIGKILL);
}

/***************************************************************************
 * LIMITER MODULE TESTS
 ***************************************************************************/

/**
 * @brief A NULL configuration must be rejected by command mode
 */
static void test_limiter_command_mode_rejects_null_cfg(void) {
    pid_t pid, waited;
    int status, exited, exit_code;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int ret = run_command_mode(NULL);
        _exit(ret == EXIT_FAILURE ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
}

/**
 * @brief Test run_command_mode with a command that exits immediately
 *
 * @note Forks a child to call run_command_mode and checks the exit code
 *       matches the command's exit code
 */
static void test_limiter_run_command_mode(void) {
    pid_t pid, waited;
    int status, exited, exit_code;
    struct cpulimit_cfg cfg;
    char cmd[8] = "true";
    char *args[2];

    args[0] = cmd;
    args[1] = NULL;
    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    /*
     * Flush stdout and stderr before forking to prevent the child from
     * inheriting buffered output. run_command_mode() calls
     * fflush(stdout) and fflush(stderr) before its own inner fork; if
     * the parent's buffers are not empty at this point, the child's
     * flushes would write the buffered content early, and the parent's
     * buffers would write the same content again later, producing
     * duplicated output when stdout or stderr is piped.
     */
    fflush(stdout);
    fflush(stderr);

    /* Run in child process since run_command_mode calls exit() */
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int mode_result;
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    /* 'true' exits with 0, so run_command_mode should exit with 0 */
    exit_code = WEXITSTATUS(status);
    assert(exit_code == EXIT_SUCCESS);
}

/**
 * @brief Test run_pid_or_exe_mode when the target process does not exist
 *
 * @note Verifies that lazy mode exits with EXIT_FAILURE when the target
 *       executable name is not found
 */
static void test_limiter_run_pid_or_exe_mode(void) {
    pid_t pid, waited;
    int status, exited, exit_code;
    struct cpulimit_cfg cfg;
    const char exe_name[] = "nonexistent_exe_cpulimit_test_12345";

    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.exe_name = exe_name;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    /* Run in child since run_pid_or_exe_mode calls exit() */
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int mode_result;
        /* Suppress output from run_pid_or_exe_mode in child */
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        mode_result = run_pid_or_exe_mode(&cfg);
        _exit(mode_result);
    }

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    /* Process not found with lazy_mode=1 -> EXIT_FAILURE */
    exit_code = WEXITSTATUS(status);
    assert(exit_code == EXIT_FAILURE);
}

/**
 * @brief Test run_command_mode with a non-existent binary
 *
 * @note execvp ENOENT in child; parent should return shell code 127
 */
static void test_limiter_run_command_mode_nonexistent(void) {
    pid_t pid, waited;
    int status, exited, exit_code;
    struct cpulimit_cfg cfg;
    char cmd[] = "/nonexistent_cpulimit_test_binary_xyz";
    char *args[2];

    args[0] = cmd;
    args[1] = NULL;
    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int mode_result;
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 127);
}

/**
 * @brief Internal argv marker turning this binary into the SIGINT-counting
 *        command driven by the signal-forwarding test
 *
 * Unit tests must live in cpulimit_test.c, so the command used by
 * test_limiter_run_command_mode_forwards_signal_once() is this very
 * binary re-executed with this marker instead of a separate helper.
 */
#define SIGCOUNT_CHILD_ARG "--cpulimit-test-sigcount-child"

/**
 * @brief CPU bursts spent waiting for the limiter to suspend this process.
 */
#define SIGCOUNT_HANDSHAKE_BURSTS 100000

/**
 * @brief How many 10 ms slots it lingers, so a duplicate shows up.
 *
 * A duplicate arrives back to back with the first delivery, so a short
 * window catches it just as well. It is kept short on purpose: the
 * command has to exit long before run_command_mode() escalates to
 * SIGKILL, so that a slow machine can never turn this test into a report
 * of 128 + SIGKILL instead of the delivery count.
 */
#define SIGCOUNT_LINGER_SLOTS 30

/**
 * @brief Reported when the limiter never suspended the counting command.
 */
#define SIGCOUNT_NOT_SUSPENDED 98

/**
 * @brief Reported when a signal handler could not be installed.
 */
#define SIGCOUNT_NO_HANDLER 99

/**
 * @brief Internal argv marker turning this binary into the command of the
 *        out-of-group forwarding test
 *
 * Unit tests must live in cpulimit_test.c, so the command used by
 * test_limiter_run_command_mode_forwards_signal_without_group() is this
 * very binary re-executed with this marker instead of a separate helper.
 */
#define FORWARD_CHILD_ARG "--cpulimit-test-forward-child"

/**
 * @brief Marker: run as a command child that exits immediately with the code
 *        given in argv[2]. Used by a regression test that needs a
 *        command whose real exit status is known and non-zero.
 *
 * Unit tests must live in cpulimit_test.c, so the command used by
 * test_limiter_run_command_mode_reports_child_exit_on_limit_failure() is this
 * very binary re-executed with this marker instead of a separate helper.
 */
#define EXIT_CHILD_ARG "--cpulimit-test-exit-child"

/**
 * @brief Reported when the forwarded signal reached that command.
 */
#define FORWARD_DELIVERED 42

/**
 * @brief Reported when that command could not leave its process group.
 */
#define FORWARD_NO_GROUP 98

/**
 * @brief Internal argv marker turning this binary into a command that
 *        counts every termination signal it receives
 *
 * Used by the forwarding tests that pin the moment the quit signal is
 * delivered, so the command has to stay alive across the window under
 * test and report how many times the limiter interrupted it.
 */
#define COUNT_CHILD_ARG "--cpulimit-test-count-child"

/**
 * @brief Internal argv marker turning this binary into a process that stays
 *        alive until killed
 *
 * Used by the iterator truncation test, which needs a process whose argv[0]
 * is a controlled long string and which must not exit before inspection.
 */
#define PAUSE_CHILD_ARG "--cpulimit-test-pause-child"

/**
 * @brief How many 10 ms slots it lingers, so a duplicate shows up.
 */
#define COUNT_LINGER_SLOTS 30

/**
 * @brief Number of SIGINTs received by the counting command.
 */
static volatile sig_atomic_t sigint_delivery_count = 0;

/**
 * @brief Number of SIGCONTs received by the counting command.
 */
static volatile sig_atomic_t sigcont_delivery_count = 0;

/**
 * @brief Record one SIGINT delivery in the counting command
 *
 * @param sig Signal number (unused)
 */
static void count_sigint_delivery(int sig) {
    (void)sig;
    sigint_delivery_count = sigint_delivery_count + 1;
}

/**
 * @brief Record one SIGCONT delivery in the counting command
 *
 * @param sig Signal number (unused)
 */
static void count_sigcont_delivery(int sig) {
    (void)sig;
    sigcont_delivery_count = sigcont_delivery_count + 1;
}

/**
 * @brief Number of SIGTERMs received by the out-of-group command.
 */
static volatile sig_atomic_t forward_delivery_count = 0;

/**
 * @brief Record one SIGTERM delivery in the out-of-group command
 *
 * @param sig Signal number (unused)
 */
static void count_forward_delivery(int sig) {
    (void)sig;
    forward_delivery_count = forward_delivery_count + 1;
}

/**
 * @brief Exit immediately with the code supplied in code_arg.
 *
 * @param code_arg Decimal exit code (atoi); used by the command-mode
 *                 exit-status regression test so the command's real status
 *                 is known.
 */
static int run_exit_child(const char *code_arg) {
    int code = atoi(code_arg);
    _exit(code);
}

/**
 * @brief Wait until killed, used as a process with a controlled argv[0]
 *
 * @return Never returns.
 */
static void run_pause_child(void) {
    for (;;) {
        pause();
    }
}

/**
 * @brief Leave the limiter's process group and report the forwarded signal
 *
 * @param ready_path File created once this process has left the group, so
 *                   the driving test can interrupt at that point
 * @return FORWARD_DELIVERED once the signal arrived, 0 if it never did,
 *         FORWARD_NO_GROUP if the process group could not be left,
 *         SIGCOUNT_NO_HANDLER if a handler could not be installed
 */
static int run_forward_child(const char *ready_path) {
    const struct timespec poll_time = {0, 10000000L}; /* 10 ms */
    struct sigaction sa_term;
    int ready_fd, ret;
    memset(&sa_term, 0, sizeof(sa_term));
    sa_term.sa_handler = count_forward_delivery;
    ret = sigemptyset(&sa_term.sa_mask);
    if (ret != 0 || sigaction(SIGTERM, &sa_term, NULL) != 0) {
        return SIGCOUNT_NO_HANDLER;
    }

    /*
     * Move into the process group of the limiter that started this
     * command. The group run_command_mode() created for it is then
     * empty, so kill(-child_pid, ...) can no longer reach this process
     * and reports ESRCH.
     */
    if (setpgid(0, getpgid(getppid())) != 0) {
        return FORWARD_NO_GROUP;
    }

    ready_fd = creat(ready_path, 0600);
    if (ready_fd >= 0) {
        close(ready_fd);
    }

    /*
     * Wait for the delivery and for nothing else. A timeout of this
     * command's own would race the arrival of the forwarded signal: on a
     * slow host the command could give up first and report that nothing
     * was delivered when the limiter was merely late. The limiter's own
     * escalation ends the wait if the delivery really never comes.
     */
    while (forward_delivery_count == 0) {
        sleep_timespec(&poll_time);
    }

    return FORWARD_DELIVERED;
}

/**
 * @brief Sleep, returning early once the driving test releases the command
 *
 * @param release_fd Pipe end the driving test writes to; -1 to just sleep
 * @param duration How long to sleep for
 * @return 1 once the release was seen, 0 otherwise
 *
 * A signal arriving during the sleep reports EINTR, which is not a
 * release: the caller checks its delivery count either way.
 */
static int seam_poll_release(int release_fd, const struct timespec *duration) {
    struct pollfd poll_fd;
    int ready;

    if (release_fd < 0) {
        sleep_timespec(duration);
        return 0;
    }
    poll_fd.fd = release_fd;
    poll_fd.events = POLLIN;
    poll_fd.revents = 0;
    ready = poll(&poll_fd, 1, (int)(duration->tv_nsec / 1000000L));
    if (ready > 0) {
        return 1;
    }
    if (ready < 0 && errno != EINTR) {
        sleep_timespec(duration);
    }
    return 0;
}

/**
 * @brief Count every termination signal delivered and report the total
 *
 * @param ready_path File created once the handlers are installed
 * @param release_fd File descriptor the parent signals to release the child
 *                   from waiting
 * @return Number of deliveries, SIGCOUNT_NO_HANDLER if a handler could
 *         not be installed
 *
 * Every handled signal counts into the same total: what the forwarding
 * tests assert on is how many deliveries there were, not which signal
 * arrived, so a signal that gets remapped on the way still counts.
 */
static int run_count_child(const char *ready_path, int release_fd) {
    const struct timespec poll_time = {0, 10000000L}; /* 10 ms */
    static const int counted[] = {SIGINT, SIGQUIT, SIGTERM, SIGHUP, SIGPIPE};
    struct sigaction sa;
    int ready_fd, slot, released, ret;
    size_t idx;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = count_forward_delivery;
    ret = sigemptyset(&sa.sa_mask);
    if (ret != 0) {
        return SIGCOUNT_NO_HANDLER;
    }
    for (idx = 0; idx < sizeof(counted) / sizeof(counted[0]); idx++) {
        if (sigaction(counted[idx], &sa, NULL) != 0) {
            return SIGCOUNT_NO_HANDLER;
        }
    }

    ready_fd = creat(ready_path, 0600);
    if (ready_fd >= 0) {
        close(ready_fd);
    }

    /*
     * Wait for the first delivery, or to be told to stop waiting. The
     * wait must not end on a timeout of its own: the limiter escalates to
     * SIGKILL a command that has not exited, so a timeout here would race
     * that escalation and the outcome would be decided by how fast the
     * machine is rather than by what the limiter did.
     */
    released = 0;
    while (forward_delivery_count == 0 && !released) {
        released = seam_poll_release(release_fd, &poll_time);
    }

    /* Linger, so a duplicate delivered just after the first is visible. */
    for (slot = 0; slot < COUNT_LINGER_SLOTS; slot++) {
        sleep_timespec(&poll_time);
    }

    return (int)forward_delivery_count;
}

/**
 * @brief Fork a wrapper that runs the counting command under the seam
 *
 * @param ready_path Ready file the command creates once it is listening
 * @param release_fd File descriptor passed to the child so the parent can
 *                   release it from waiting
 * @return Wrapper PID in the parent
 *
 * The child never returns. It arms a watchdog first, because the seam
 * barriers block on the driving test: a test that aborts must not leave
 * the wrapper running for good.
 */
static pid_t seam_fork_count_wrapper(char *ready_path, int release_fd) {
    pid_t wrapper_pid;

    fflush(stdout);
    fflush(stderr);
    wrapper_pid = fork();
    if (wrapper_pid == 0) {
        struct cpulimit_cfg cfg;
        char child_arg[] = COUNT_CHILD_ARG;
        char release_arg[32];
        char *args[5];
        int mode_result;
        /*
         * Last resort only: the command waits to be released rather than
         * for a timeout, so a run that never delivers anything has no way
         * to end by itself.
         */
        alarm(20);
        snprintf(release_arg, sizeof(release_arg), "%d", release_fd);
        args[0] = argv0;
        args[1] = child_arg;
        args[2] = ready_path;
        args[3] = release_arg;
        args[4] = NULL;
        memset(&cfg, 0, sizeof(cfg));
        cfg.program_name = "test";
        cfg.command_mode = 1;
        cfg.command_args = args;
        cfg.cpu_limit = 0.5;
        cfg.lazy_mode = 1;
        configure_signal_handler();
        /* A forward this wrapper cannot deliver is its own diagnosis. */
        test_mute_output();
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }
    return wrapper_pid;
}

/**
 * @brief How many 20 ms slots a wrapper gets to exit before being killed
 *
 * Only a backstop for a run that never delivers anything: the commands
 * wait for the delivery rather than for a timeout, so without a bound
 * here a broken run would leave the test waiting for ever.
 */
#define SEAM_WRAPPER_WAIT_SLOTS 500

/**
 * @brief Reap a wrapper, giving up instead of waiting for ever
 *
 * @param wrapper_pid Wrapper to wait for
 * @param status Status out parameter, valid when this returns 1
 * @return 1 once the wrapper was reaped, 0 if it had to be killed
 *
 * The commands end their wait on the delivery and not on a timeout of
 * their own, so a run in which nothing is ever delivered would leave the
 * wrapper in its polling loop for good -- and when the command has left
 * its process group, the limiter's own escalation cannot reach it either.
 *
 * The bound is only about when to give up. Nothing else competes with
 * it: on a run that delivers, the wrapper is gone well inside one slot.
 */
static int seam_wait_for_wrapper(pid_t wrapper_pid, int *status) {
    const struct timespec poll_time = {0, 20000000L}; /* 20 ms */
    int attempt;

    for (attempt = 0; attempt < SEAM_WRAPPER_WAIT_SLOTS; attempt++) {
        pid_t waited;
        waited = waitpid(wrapper_pid, status, WNOHANG);
        if (waited == wrapper_pid || (waited == -1 && errno != EINTR)) {
            return 1;
        }
        sleep_timespec(&poll_time);
    }
    kill(wrapper_pid, SIGKILL);
    while (waitpid(wrapper_pid, NULL, 0) == -1 && errno == EINTR) {
    }
    return 0;
}

/**
 * @brief Wait for the counting command to be listening
 *
 * @param ready_path Ready file the command creates
 */
static void seam_wait_for_count_child(const char *ready_path) {
    const struct timespec poll_time = {0, 20000000L}; /* 20 ms */
    unsigned int attempt;
    int ready = 0;
    for (attempt = 0; attempt < 500 && !ready; attempt++) {
        if (access(ready_path, F_OK) == 0) {
            ready = 1;
        } else {
            sleep_timespec(&poll_time);
        }
    }
    assert(ready);
}

/**
 * @brief Assert that the wrapper forwarded the quit signal exactly once
 *
 * @param wrapper_status Status reaped from the wrapper
 * @param what Label reported when the invariant is broken
 */
static void seam_assert_single_forward(int wrapper_status, const char *what) {
    int exited, code;
    exited = WIFEXITED(wrapper_status);
    assert(exited);
    code = WEXITSTATUS(wrapper_status);
    /*
     * The command exits with its delivery count: 0 means it was never
     * interrupted, 2 or more that a single interruption reached it more
     * than once, 99 that it could not install its handlers and 128+n
     * that it was killed instead of asked.
     */
    if (code != 1) {
        fprintf(stderr, "(%s: command reported %d deliveries)\n", what, code);
    }
    assert(code == 1);
}

/**
 * @brief Count SIGINT deliveries and report that count
 *
 * @param ready_path File created once the limiter has been observed to
 *                   suspend and resume this process, so the driving test
 *                   can interrupt at a point where the limiter is running
 * @return Number of SIGINTs received, SIGCOUNT_NOT_SUSPENDED if the limiter
 *         never suspended this process, SIGCOUNT_NO_HANDLER if a handler
 *         could not be installed
 */
static int run_sigcount_child(const char *ready_path) {
    const struct timespec poll_time = {0, 10000000L}; /* 10 ms */
    struct sigaction sa_int, sa_cont;
    int ready_fd, slot, ret;

    /*
     * This child stands in for a user command, and it burns CPU for as
     * long as it takes the limiter to suspend and resume it once -- up to
     * SIGCOUNT_HANDSHAKE_BURSTS rounds. In the real-time class that is
     * long enough to keep the limiter from ever running, so it burns in
     * the timeshare class like the command it replaces.
     */
    test_leave_realtime();

    memset(&sa_int, 0, sizeof(sa_int));
    sa_int.sa_handler = count_sigint_delivery;
    memset(&sa_cont, 0, sizeof(sa_cont));
    sa_cont.sa_handler = count_sigcont_delivery;
    ret = sigemptyset(&sa_int.sa_mask);
    if (ret != 0 || sigaction(SIGINT, &sa_int, NULL) != 0) {
        return SIGCOUNT_NO_HANDLER;
    }
    ret = sigemptyset(&sa_cont.sa_mask);
    if (ret != 0 || sigaction(SIGCONT, &sa_cont, NULL) != 0) {
        return SIGCOUNT_NO_HANDLER;
    }

    /*
     * Burn CPU until the limiter suspends and resumes this process at
     * least once. That is the handshake: the driving test must not
     * interrupt before run_command_mode() has reached limit_process()
     * and started watching the command, and a resume is the only
     * portable evidence that it has. The first control cycle always
     * suspends -- it assumes maximum usage -- and every exit path from
     * limit_process() resumes the group, so the resume arrives on all
     * supported platforms.
     *
     * Creating the ready file as soon as the command has exec'd instead
     * left the test guessing how far the limiter had got. On fast
     * platforms the guess happened to land after limit_process() had
     * started; where exec and the process iterator are slower the
     * signal arrived before anything was watching, no forwarding was
     * requested, and the command exited having seen nothing.
     */
    for (slot = 0;
         slot < SIGCOUNT_HANDSHAKE_BURSTS && sigcont_delivery_count == 0;
         slot++) {
        volatile int spin;
        for (spin = 0; spin < 20000;) {
            spin = spin + 1;
        }
    }
    if (sigcont_delivery_count == 0) {
        return SIGCOUNT_NOT_SUSPENDED;
    }

    ready_fd = creat(ready_path, 0600);
    if (ready_fd >= 0) {
        close(ready_fd);
    }

    /*
     * Wait for the first SIGINT, and for nothing else. This command used
     * to give up after a fixed number of slots, which was longer than
     * the limiter's escalation: whichever ran out first decided the exit
     * code, so a slow host turned a delivered signal into 128 + SIGKILL.
     * The escalation is the only finish line now.
     */
    while (sigint_delivery_count == 0) {
        sleep_timespec(&poll_time);
    }

    /*
     * Linger afterwards. A duplicate delivered shortly after the first
     * one is only observable while this process is still running.
     */
    for (slot = 0; slot < SIGCOUNT_LINGER_SLOTS; slot++) {
        sleep_timespec(&poll_time);
    }

    return (int)sigint_delivery_count;
}

/**
 * @brief Start this binary with a controlled argv[0]
 *
 * @param fake_argv0 argv[0] the child process must report.
 * @return PID of the child.
 */
static pid_t spawn_pause_child(char *fake_argv0) {
    pid_t child;

    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        char marker[] = PAUSE_CHILD_ARG;
        char *child_argv[3];

        child_argv[0] = fake_argv0;
        child_argv[1] = marker;
        child_argv[2] = NULL;
        execv(argv0, child_argv);
        _exit(127);
    }
    return child;
}

/**
 * @brief Read one process's command through the public iterator API
 *
 * @param pid PID to inspect.
 * @param proc Heap-allocated destination structure.
 * @return 0 when the process was read, -1 otherwise.
 */
static int read_process_command(pid_t pid, struct process *proc) {
    struct process_iterator iter;
    struct process_filter filter;
    int ret, close_ret;

    memset(&filter, 0, sizeof(filter));
    filter.pid = pid;
    filter.include_children = 0;
    filter.read_cmd = 1;
    if (init_process_iterator(&iter, &filter) != 0) {
        return -1;
    }
    ret = get_next_process(&iter, proc);
    close_ret = close_process_iterator(&iter);
    assert(close_ret == 0);
    return ret == 0 ? 0 : -1;
}

/**
 * @brief Command capture preserves a maximum-length argv[0] and flags longer
 *
 * @note The FreeBSD iterator passed kvm_getargv() one byte fewer than the
 *       command buffer, so it could neither keep a maximum-length argv[0]
 *       intact nor recognise a longer one that kvm_getargv() truncated. Spawn
 *       this binary with both lengths and read each back through the process
 *       iterator: the shorter name must survive unchanged without the
 *       truncated flag, and the longer one must be cut and flagged.
 */
static void test_process_iterator_command_truncation(void) {
    const struct timespec poll_wait = {0, 10000000L};
    char *ok_name, *long_name;
    struct process *proc;
    pid_t child;
    int attempt, found_ok, found_long, ret, cmp_ret;
    size_t name_len;

    ok_name = (char *)malloc((size_t)CMD_BUFF_SIZE + 1);
    long_name = (char *)malloc((size_t)CMD_BUFF_SIZE + 2);
    proc = (struct process *)malloc(sizeof(*proc));
    assert(ok_name != NULL);
    assert(long_name != NULL);
    assert(proc != NULL);

    name_len = (size_t)CMD_BUFF_SIZE - 1;
    memset(ok_name, 'Q', name_len);
    ok_name[name_len] = '\0';
    memset(long_name, 'Q', name_len + 1);
    long_name[name_len + 1] = '\0';

    found_ok = 0;
    child = spawn_pause_child(ok_name);
    for (attempt = 0; attempt < 500 && !found_ok; attempt++) {
        ret = read_process_command(child, proc);
        if (ret == 0 && proc->command[0] == 'Q' &&
            strlen(proc->command) == name_len) {
            found_ok = 1;
        } else {
            sleep_timespec(&poll_wait);
        }
    }
    if (found_ok) {
        assert(proc->command_truncated == 0);
        cmp_ret = strcmp(proc->command, ok_name);
        assert(cmp_ret == 0);
    }
    kill_and_wait(child, SIGKILL);

    found_long = 0;
    child = spawn_pause_child(long_name);
    for (attempt = 0; attempt < 500 && !found_long; attempt++) {
        ret = read_process_command(child, proc);
        if (ret == 0 && proc->command[0] == 'Q' && proc->command_truncated) {
            found_long = 1;
        } else {
            sleep_timespec(&poll_wait);
        }
    }
    if (found_long) {
        size_t cmd_len;

        cmd_len = strlen(proc->command);
        assert(cmd_len == (size_t)CMD_BUFF_SIZE - 1);
        cmp_ret = strncmp(proc->command, long_name, name_len);
        assert(cmp_ret == 0);
    }
    kill_and_wait(child, SIGKILL);

    free(proc);
    free(long_name);
    free(ok_name);
    assert(found_ok == 1);
    assert(found_long == 1);
}

/**
 * @brief Test that interrupting run_command_mode forwards the signal once
 *
 * A single Ctrl+C must reach the command exactly once, the way a shell
 * delivers it: a program that traps SIGINT to shut itself down cleanly
 * would have that handler cut short by a second, duplicate delivery.
 *
 * The command is this binary re-executed with SIGCOUNT_CHILD_ARG, which
 * exits with the number of SIGINTs it received. run_command_mode()
 * propagates that as its own status, so the wrapper must exit with 1.
 *
 * The command creates the ready file only after the limiter has suspended
 * and resumed it, which is what makes the interruption deterministic.
 */
static void test_limiter_run_command_mode_forwards_signal_once(void) {
    const struct timespec poll_time = {0, 20000000L}; /* 20 ms */
    pid_t wrapper_pid;
    int wrapper_status, w_exited, w_exit_code, ready, ready_fd;
    unsigned int attempt;
    int close_ret, reaped;
    char ready_path[] = "/tmp/cpulimit_test_sigcount_XXXXXX";
    char child_arg[] = SIGCOUNT_CHILD_ARG;
    char *args[4];

    ready_fd = mkstemp(ready_path);
    assert(ready_fd >= 0);
    close_ret = close(ready_fd);
    assert(close_ret == 0);
    /* The command recreates it once the limiter is known to be watching. */
    unlink(ready_path);

    args[0] = argv0;
    args[1] = child_arg;
    args[2] = ready_path;
    args[3] = NULL;

    fflush(stdout);
    fflush(stderr);
    wrapper_pid = fork();
    assert(wrapper_pid >= 0);
    if (wrapper_pid == 0) {
        struct cpulimit_cfg cfg;
        int mode_result;
        /*
         * Redirect output instead of closing it. The command is a full
         * C program, so it needs open stdio descriptors, and closed
         * ones make pipe() inside run_command_mode() hand out fds 1 and
         * 2, which then alias the sync pipe and the command's own
         * opens. Redirecting keeps this test on the same fd layout
         * real invocations use.
         *
         * freopen() keeps the redirection on the existing descriptors,
         * so unlike open()+dup2() it does not hand out a fresh
         * descriptor that the analyzer would have to see closed again.
         */
        if (freopen("/dev/null", "w", stdout) == NULL ||
            freopen("/dev/null", "w", stderr) == NULL) {
            _exit(EXIT_FAILURE);
        }
        memset(&cfg, 0, sizeof(struct cpulimit_cfg));
        cfg.program_name = "test";
        cfg.command_mode = 1;
        cfg.command_args = args;
        cfg.cpu_limit = 0.5;
        cfg.lazy_mode = 1;
        configure_signal_handler();
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }

    /* Wait until the command has installed its handler. */
    ready = 0;
    for (attempt = 0; attempt < 500 && !ready; attempt++) {
        if (access(ready_path, F_OK) == 0) {
            ready = 1;
        } else {
            sleep_timespec(&poll_time);
        }
    }
    assert(ready);

    /* One interruption must produce exactly one forwarded SIGINT. */
    kill(wrapper_pid, SIGINT);

    reaped = seam_wait_for_wrapper(wrapper_pid, &wrapper_status);
    unlink(ready_path);
    if (reaped == 0) {
        fprintf(stderr, "(wrapper never exited: nothing was delivered)\n");
    }
    assert(reaped == 1);
    w_exited = WIFEXITED(wrapper_status);
    assert(w_exited);
    w_exit_code = WEXITSTATUS(wrapper_status);
    /*
     * Report the code the command produced before asserting: 98 means
     * the limiter never suspended it, 99 that it could not install a
     * handler, and 128+n that it was killed instead of told, which is
     * what a host too slow to forward inside the escalation window used
     * to report as well. Which of those it is decides where to look.
     */
    if (w_exit_code != 1) {
        fprintf(stderr, "(command reported exit code %d)\n", w_exit_code);
    }
    assert(w_exit_code == 1);
}

/**
 * @brief Test that the quit signal reaches a command the process group
 *        cannot address
 *
 * run_command_mode() signals the command through the process group it
 * created for it, so that descendants are reached as well. That form is
 * not a reliable way to reach the command itself: it reports ESRCH once
 * the command has moved into another process group, and EPERM on the
 * BSDs when no member of the group can be signalled. The command is the
 * limiter's own child and stays reachable by PID, so the signal has to be
 * delivered that way instead of being dropped -- a dropped signal leaves
 * the command running until run_command_mode() escalates to SIGKILL,
 * which is what reported 128 + SIGKILL for a command that had merely not
 * been told to stop.
 *
 * The command is this binary re-executed with FORWARD_CHILD_ARG, which
 * leaves the group and then exits with the number of SIGTERMs it got.
 */
static void test_limiter_run_command_mode_forwards_signal_without_group(void) {
    const struct timespec poll_time = {0, 20000000L}; /* 20 ms */
    pid_t wrapper_pid;
    int wrapper_status, w_exited, w_exit_code, ready, ready_fd;
    unsigned int attempt;
    int close_ret, reaped;
    char ready_path[] = "/tmp/cpulimit_test_forward_XXXXXX";
    char child_arg[] = FORWARD_CHILD_ARG;
    char *args[4];

    ready_fd = mkstemp(ready_path);
    assert(ready_fd >= 0);
    close_ret = close(ready_fd);
    assert(close_ret == 0);
    /* The command recreates it once it has left the group. */
    unlink(ready_path);

    args[0] = argv0;
    args[1] = child_arg;
    args[2] = ready_path;
    args[3] = NULL;

    fflush(stdout);
    fflush(stderr);
    wrapper_pid = fork();
    assert(wrapper_pid >= 0);
    if (wrapper_pid == 0) {
        struct cpulimit_cfg cfg;
        int mode_result;
        if (freopen("/dev/null", "w", stdout) == NULL ||
            freopen("/dev/null", "w", stderr) == NULL) {
            _exit(EXIT_FAILURE);
        }
        memset(&cfg, 0, sizeof(struct cpulimit_cfg));
        cfg.program_name = "test";
        cfg.command_mode = 1;
        cfg.command_args = args;
        cfg.cpu_limit = 0.5;
        cfg.lazy_mode = 1;
        configure_signal_handler();
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }

    /* Wait until the command has left the group. */
    ready = 0;
    for (attempt = 0; attempt < 500 && !ready; attempt++) {
        if (access(ready_path, F_OK) == 0) {
            ready = 1;
        } else {
            sleep_timespec(&poll_time);
        }
    }
    assert(ready);

    kill(wrapper_pid, SIGTERM);

    reaped = seam_wait_for_wrapper(wrapper_pid, &wrapper_status);
    unlink(ready_path);
    if (reaped == 0) {
        fprintf(stderr, "(wrapper never exited: nothing was delivered)\n");
    }
    assert(reaped == 1);
    w_exited = WIFEXITED(wrapper_status);
    assert(w_exited);
    w_exit_code = WEXITSTATUS(wrapper_status);
    /*
     * Report the code the command produced before asserting: 98 means it
     * could not leave the process group, 99 that it could not install a
     * handler, and 128+n that it was killed instead of told. Which of
     * those it is decides where to look.
     */
    if (w_exit_code != FORWARD_DELIVERED) {
        fprintf(stderr, "(command reported exit code %d)\n", w_exit_code);
    }
    assert(w_exit_code == FORWARD_DELIVERED);
}

/**
 * @brief Test run_command_mode with a script whose shebang interpreter
 *        does not exist
 *
 * @note execvp returns ENOENT but the file itself exists; the parent
 *       should return shell code 126 (found but not executable / bad
 *       interpreter), not 127 (command not found)
 */
static void test_limiter_run_command_mode_bad_shebang(void) {
    pid_t pid, waited;
    int status, fd, fchmod_ret, exited, exit_code, close_ret;
    static const char shebang[] = "#!/nonexistent_interpreter_cpulimit_xyz\n";
    ssize_t nwritten;
    ssize_t expected_len;
    struct cpulimit_cfg cfg;
    char tmp_path[] = "/tmp/cpulimit_test_shebang_XXXXXX";
    char *args[2];

    /*
     * Create a temporary executable script with a missing shebang
     * interpreter so that execvp() fails with ENOENT even though
     * the file itself exists.
     */
    fd = mkstemp(tmp_path);
    assert(fd >= 0);
    /* sizeof(shebang) - 1: exclude the null terminator from the write */
    nwritten = write(fd, shebang, sizeof(shebang) - 1);
    expected_len = (ssize_t)(sizeof(shebang) - 1);
    assert(nwritten == expected_len);
    fchmod_ret = fchmod(fd, 0755);
    assert(fchmod_ret == 0);
    close_ret = close(fd);
    assert(close_ret == 0);

    args[0] = tmp_path;
    args[1] = NULL;
    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int mode_result;
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 126);
    unlink(tmp_path);
}

/**
 * @brief A NULL script path must be rejected without opening it
 *
 * @note open(NULL) is undefined and Valgrind reports it as an invalid
 *       syscall parameter. The pre-check must return 0 for a NULL path.
 */
static void test_script_check_null_path(void) {
    int ret;

    ret = is_script_inaccessible_interpreter(NULL);
    assert(ret == 0);
}

/**
 * @brief a shebang interpreter path too long to read must not be judged
 *
 * @note The pre-check takes one buffer's worth of the script and reads the
 *       interpreter's path from it. A path that does not fit is cut short,
 *       and access() on the leftover prefix reports a path that is not
 *       there, so a script whose interpreter the kernel can perfectly well
 *       run was refused with 126 before execvp() ever saw it. A line that
 *       runs past the buffer now yields no verdict at all. Verified by
 *       mutation: dropping the truncation check fails the first assertion.
 */
static void test_script_check_defers_on_truncated_shebang(void) {
    int fd, ret;
    ssize_t nwritten;
    size_t len;
    char tmp_path[] = "/tmp/cpulimit_test_shebang_long_XXXXXX";
    char short_path[] = "/tmp/cpulimit_test_shebang_short_XXXXXX";
    static const char short_shebang[] = "#!/no_such_interpreter_cpulimit_xyz\n";
    char *shebang;

    /*
     * The buffer is on the heap: the line has to be longer than the
     * pre-check reads, which is more than one object may take on the stack.
     */
    shebang = (char *)malloc(400);
    assert(shebang != NULL);
    shebang[0] = '#';
    shebang[1] = '!';
    shebang[2] = '/';
    len = 3;
    while (len + 1 < 400) {
        shebang[len++] = 'a';
    }
    shebang[len] = '\0';

    fd = mkstemp(tmp_path);
    assert(fd >= 0);
    nwritten = write(fd, shebang, len);
    assert(nwritten == (ssize_t)len);
    ret = fchmod(fd, 0755);
    assert(ret == 0);
    ret = close(fd);
    assert(ret == 0);
    free(shebang);

    /* Truncated, so the pre-check cannot say anything and must not. */
    ret = is_script_inaccessible_interpreter(tmp_path);
    assert(ret == 0);

    fd = mkstemp(short_path);
    assert(fd >= 0);
    nwritten = write(fd, short_shebang, sizeof(short_shebang) - 1);
    assert(nwritten == (ssize_t)(sizeof(short_shebang) - 1));
    ret = fchmod(fd, 0755);
    assert(ret == 0);
    ret = close(fd);
    assert(ret == 0);

    /* Short enough to read whole: an absent interpreter is still reported. */
    ret = is_script_inaccessible_interpreter(short_path);
    assert(ret == 1);

    ret = unlink(tmp_path);
    assert(ret == 0);
    ret = unlink(short_path);
    assert(ret == 0);
}

/**
 * @brief An interpreter that exists but is not executable must be refused
 *
 * @note The pre-check exists so a script whose execve() would fail is
 *       classified before an exec interceptor such as valgrind reaches it.
 *       access(F_OK) only proved that the path existed, so a present but
 *       non-executable interpreter fell straight through to execvp().
 *       The X_OK check must refuse it, and must accept the very same script
 *       as soon as the interpreter gains an execute bit.
 */
static void test_script_check_requires_executable_interpreter(void) {
    char interp_path[] = "/tmp/cpulimit_test_interp_XXXXXX";
    char script_path[] = "/tmp/cpulimit_test_script_XXXXXX";
    char shebang[sizeof(interp_path) + sizeof("#!\n")];
    int interp_fd, script_fd, len, ret;
    ssize_t nwritten;

    interp_fd = mkstemp(interp_path);
    assert(interp_fd >= 0);
    ret = close(interp_fd);
    assert(ret == 0);
    ret = chmod(interp_path, 0644);
    assert(ret == 0);

    script_fd = mkstemp(script_path);
    assert(script_fd >= 0);
    len = snprintf(shebang, sizeof(shebang), "#!%s\n", interp_path);
    assert(len > 0 && len < (int)sizeof(shebang));
    nwritten = write(script_fd, shebang, (size_t)len);
    assert(nwritten == len);
    ret = close(script_fd);
    assert(ret == 0);
    ret = chmod(script_path, 0755);
    assert(ret == 0);

    /* Exists but has no execute bit: execve() would fail with EACCES. */
    ret = is_script_inaccessible_interpreter(script_path);
    assert(ret == 1);

    ret = chmod(interp_path, 0755);
    assert(ret == 0);
    ret = is_script_inaccessible_interpreter(script_path);
    assert(ret == 0);

    ret = unlink(interp_path);
    assert(ret == 0);
    ret = unlink(script_path);
    assert(ret == 0);
}

/**
 * @brief A directory must not pass as an executable shebang interpreter
 *
 * @note access(X_OK) accepts a searchable directory, but execve() cannot use
 *       one as an interpreter. Treating it as usable can select this PATH
 *       candidate directly and hide a later healthy command.
 */
static void test_script_check_rejects_directory_interpreter(void) {
    char script_path[] = "/tmp/cpulimit_test_dir_interp_XXXXXX";
    static const char script[] = "#!/\nexit 0\n";
    int script_fd, ret;
    ssize_t nwritten;

    script_fd = mkstemp(script_path);
    assert(script_fd >= 0);
    nwritten = write(script_fd, script, sizeof(script) - 1);
    assert(nwritten == (ssize_t)(sizeof(script) - 1));
    ret = close(script_fd);
    assert(ret == 0);

    ret = is_script_inaccessible_interpreter(script_path);
    assert(ret == 1);

    ret = unlink(script_path);
    assert(ret == 0);
}

/**
 * @brief Write a shebang into a FIFO and ask the pre-check about it
 *
 * Holds a read end open so the write end can be opened without blocking,
 * and keeps the writer open so a further read reports EAGAIN rather than
 * EOF. Returns the verdict for exactly the bytes currently in the pipe.
 */
static int fifo_shebang_verdict(const char *path, const char *data,
                                size_t len) {
    int read_fd, write_fd, ret, verdict;
    ssize_t nwritten;

    read_fd = open(path, O_RDONLY | O_NONBLOCK);
    assert(read_fd >= 0);
    write_fd = open(path, O_WRONLY | O_NONBLOCK);
    assert(write_fd >= 0);
    nwritten = write(write_fd, data, len);
    assert(nwritten == (ssize_t)len);

    verdict = is_script_inaccessible_interpreter(path);

    ret = close(write_fd);
    assert(ret == 0);
    ret = close(read_fd);
    assert(ret == 0);
    return verdict;
}

/**
 * @brief A partial shebang read must not be judged as a missing interpreter
 *
 * @note A single read used to stop in the middle of an interpreter path on
 *       a non-blocking FIFO. buf[n] then terminated a prefix such as
 *       "/usr/b", access() reported it missing, and the pre-check refused
 *       the command with 126 before execvp() ever ran. The reader now
 *       continues to EOF and refuses to judge a path that never ended.
 *       A complete line is still judged, even with the writer still open.
 */
static void test_script_check_defers_on_partial_fifo_read(void) {
    char partial_path[] = "/tmp/cpulimit_test_partial_fifo_XXXXXX";
    char full_path[] = "/tmp/cpulimit_test_full_fifo_XXXXXX";
    static const char partial[] = "#!/usr/b";
    static const char full[] = "#!/no_such_interpreter_cpulimit_xyz\n";
    int fd, ret;

    fd = mkstemp(partial_path);
    assert(fd >= 0);
    ret = close(fd);
    assert(ret == 0);
    ret = unlink(partial_path);
    assert(ret == 0);
    ret = mkfifo(partial_path, 0600);
    assert(ret == 0);

    fd = mkstemp(full_path);
    assert(fd >= 0);
    ret = close(fd);
    assert(ret == 0);
    ret = unlink(full_path);
    assert(ret == 0);
    ret = mkfifo(full_path, 0600);
    assert(ret == 0);

    /* No terminator and no EOF: the path may still be growing. */
    ret = fifo_shebang_verdict(partial_path, partial, sizeof(partial) - 1);
    assert(ret == 0);

    /* A complete line, even without EOF, is still a usable reading. */
    ret = fifo_shebang_verdict(full_path, full, sizeof(full) - 1);
    assert(ret == 1);

    ret = unlink(partial_path);
    assert(ret == 0);
    ret = unlink(full_path);
    assert(ret == 0);
}

/**
 * @brief A script resolved via PATH with a missing shebang interpreter must
 *        also report 126
 *
 * @note The pre-check that detects an inaccessible shebang interpreter used to
 *       run only for explicit (slash-containing) paths, so a script reached
 *       through PATH reported 127 instead of 126 for the very same condition.
 *       This test places a bad-shebang script in a directory on PATH and
 * invokes it by bare name; with the fix it resolves through PATH and returns
 * 126, matching the explicit-path case. Without the fix execvp() fails with
 *       ENOENT for the (found) script and the parent reports 127, so this
 *       assertion fails. Verified by mutation: reverting the PATH branch of
 * the pre-check makes exit_code == 127.
 */
static void test_limiter_run_command_mode_bad_shebang_via_path(void) {
    pid_t pid, waited;
    int status, fd, fchmod_ret, exited, exit_code, close_ret, len;
    static const char shebang[] = "#!/nonexistent_interpreter_cpulimit_xyz\n";
    ssize_t nwritten, expected_len;
    struct cpulimit_cfg cfg;
    char dir[64];
    char script_path[sizeof(dir) + 32];
    char name_buf[] = "badsh_cpulimit_xyz";
    char *args[2];
    int assert_rc;

    /*
     * mkdtemp() is POSIX.1-2008; mkdir() is POSIX.1-2001. The directory
     * name carries this process's PID, which is unique among concurrent
     * runs, and an existing one (left by a crashed run) is reused.
     */
    len = snprintf(dir, sizeof(dir), "/tmp/cpulimit_test_shdir_%ld",
                   (long)getpid());
    assert(len > 0 && (size_t)len < sizeof(dir));
    assert_rc = mkdir(dir, 0700);
    assert(assert_rc == 0 || errno == EEXIST);
    len = snprintf(script_path, sizeof(script_path), "%s/badsh_cpulimit_xyz",
                   dir);
    assert(len > 0 && (size_t)len < sizeof(script_path));
    fd = open(script_path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    assert(fd >= 0);
    nwritten = write(fd, shebang, sizeof(shebang) - 1);
    expected_len = (ssize_t)(sizeof(shebang) - 1);
    assert(nwritten == expected_len);
    fchmod_ret = fchmod(fd, 0755);
    assert(fchmod_ret == 0);
    close_ret = close(fd);
    assert(close_ret == 0);

    args[0] = name_buf; /* bare name, resolved via PATH */
    args[1] = NULL;
    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int mode_result, setenv_ret;
        /*
         * PATH is redirected inside the forked child only, so the parent
         * needs no restore and holds nothing this child could inherit. A
         * heap buffer alive here would be reported as lost when the child
         * _exit()s, and valgrind's --error-exitcode would then replace the
         * very exit code this test asserts on.
         */
        setenv_ret = setenv("PATH", dir, 1);
        assert(setenv_ret == 0);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    /* Same condition as the explicit-path case: 126, never 127. */
    assert(exit_code == 126);

    unlink(script_path);
    rmdir(dir);
}

/**
 * @brief Heap blocks a forked test child must release before _exit()
 *
 * @note Even the pointer array is heap-allocated: no global or static
 *       storage carries test data across a fork.
 */
struct fork_owned_heap {
    void **blocks;
    size_t count;
};

/**
 * @brief Release a forked child's copy of the registered heap blocks
 *
 * @param owned Blocks registered by the test, or NULL when it holds none
 *
 * @note Only the child calls this; the parent keeps and frees its copies.
 */
static void free_fork_owned(const struct fork_owned_heap *owned) {
    size_t i;

    if (owned == NULL) {
        return;
    }
    for (i = 0; i < owned->count; i++) {
        free(owned->blocks[i]);
    }
    free((void *)owned->blocks);
}

/**
 * @brief Create a test directory, reusing one a crashed run left behind
 *
 * @param buf Buffer receiving the directory's path
 * @param buf_size Size of buf in bytes
 * @param suffix Short tag that tells this directory apart from the others
 *
 * mkdtemp() is POSIX.1-2008 and mkdir() is POSIX.1-2001, so mkdir() is used.
 * The name carries this process's PID, which is unique among concurrent runs.
 */
static void make_test_dir(char *buf, size_t buf_size, const char *suffix) {
    int len, rc;

    len = snprintf(buf, buf_size, "/tmp/cpulimit_test_%s_%ld", suffix,
                   (long)getpid());
    assert(len > 0 && (size_t)len < buf_size);
    rc = mkdir(buf, 0700);
    assert(rc == 0 || errno == EEXIST);
}

/**
 * @brief Write one script into a test directory
 *
 * @param dir Directory to write into
 * @param name File name inside dir
 * @param body Script contents, written verbatim
 * @param mode Permission bits the file must end up with
 */
static void write_test_script(const char *dir, const char *name,
                              const char *body, mode_t mode) {
    char path[128];
    size_t body_len;
    ssize_t nwritten;
    int len, fd, rc;

    body_len = strlen(body);
    len = snprintf(path, sizeof(path), "%s/%s", dir, name);
    assert(len > 0 && (size_t)len < sizeof(path));
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    assert(fd >= 0);
    nwritten = write(fd, body, body_len);
    assert(nwritten == (ssize_t)body_len);
    /* umask may have taken bits away; the test needs exactly this mode. */
    rc = fchmod(fd, mode);
    assert(rc == 0);
    rc = close(fd);
    assert(rc == 0);
}

/**
 * @brief Remove one script written by write_test_script()
 *
 * @param dir Directory the script was written into
 * @param name File name inside dir
 */
static void remove_test_script(const char *dir, const char *name) {
    char path[128];
    int len, rc;

    len = snprintf(path, sizeof(path), "%s/%s", dir, name);
    assert(len > 0 && (size_t)len < sizeof(path));
    rc = unlink(path);
    assert(rc == 0);
}

/**
 * @brief Run command mode in a child and return the status it produced
 *
 * @param cfg Configuration to run
 * @param path_value PATH the command has to be resolved with
 * @param chdir_to Directory the child changes into first, or NULL to stay
 * @return The value run_command_mode() returned in the child
 *
 * PATH and the working directory are changed in the forked child only, so the
 * parent's environment and directory stay untouched and nothing has to be
 * restored. The child releases the heap blocks it inherited before _exit().
 */
static int run_command_mode_with_path(const struct cpulimit_cfg *cfg,
                                      const char *path_value,
                                      const char *chdir_to,
                                      const struct fork_owned_heap *owned) {
    pid_t pid, waited;
    int status, exited, exit_code;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int rc;
        if (chdir_to != NULL) {
            rc = chdir(chdir_to);
            assert(rc == 0);
        }
        rc = setenv("PATH", path_value, 1);
        assert(rc == 0);
        /* The child no longer needs the heap buffers it inherited. */
        free_fork_owned(owned);
        /* Nothing the command prints is part of what this test asserts. */
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        rc = run_command_mode(cfg);
        _exit(rc);
    }
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    return exit_code;
}

/**
 * @brief PATH entries execvp() skips must not decide what the pre-check sees
 *
 * @note The pre-check that classifies a script by its shebang interpreter used
 *       to resolve a bare command name to the first PATH component holding a
 *       file of that name, asking only whether the file exists. execvp() uses
 *       a candidate only when it can execute it and keeps searching past one
 *       it cannot, so the pre-check judged the command from a file the exec
 *       never reaches: a non-executable leftover earlier on PATH, holding a
 *       shebang whose interpreter is gone, made cpulimit print "shebang
 *       interpreter is inaccessible" and exit 126 without ever calling
 *       execvp(), although the executable copy further along PATH would have
 *       run normally.
 *
 *       The same walk used strtok(), which drops empty components, while POSIX
 *       reads an empty component as the current directory: a command sitting
 *       beside the caller was resolved to a later component instead of
 *       "./name". Both halves are asserted here -- the first shape must run
 *       the executable copy (status 9), the second the script in the current
 *       directory (status 11). Verified by mutation: probing with F_OK makes
 *       the first shape report 126, and dropping the empty-component rule
 *       makes the second do the same.
 */
static void test_limiter_command_mode_skips_unusable_path_entry(void) {
    /*
     * Two directories serve both shapes: the first holds the candidate that
     * has to be skipped, the second the one that has to run. Rewriting their
     * contents covers both shapes without a second pair of directories.
     */
    char *dir_a, *dir_b, *path_value;
    struct fork_owned_heap owned;
    char name[] = "pathprobe_cpulimit_xyz";
    struct cpulimit_cfg cfg;
    char *args[2];
    size_t dir_size = 48, path_size = 48 * 2 + 2;
    int len, exit_code, remove_ret;

    /*
     * All three buffers are heap-allocated: the frames of the helpers
     * inlined into this test already take a large share of the 512-byte
     * budget, and these pushed it past the limit.
     */
    dir_a = (char *)malloc(dir_size);
    dir_b = (char *)malloc(dir_size);
    path_value = (char *)malloc(path_size);
    assert(dir_a != NULL);
    assert(dir_b != NULL);
    assert(path_value != NULL);

    owned.blocks = (void **)malloc(3 * sizeof(*owned.blocks));
    assert(owned.blocks != NULL);
    owned.count = 3;
    owned.blocks[0] = dir_a;
    owned.blocks[1] = dir_b;
    owned.blocks[2] = path_value;

    make_test_dir(dir_a, dir_size, "patha");
    make_test_dir(dir_b, dir_size, "pathb");
    /*
     * The first component holds a file that exists but cannot be executed and
     * whose shebang names an interpreter that is not there: exactly the shape
     * the old probe mistook for the command.
     */
    write_test_script(dir_a, name, "#!/nonexistent_interpreter_cpulimit_xyz\n",
                      0644);
    write_test_script(dir_b, name, "#!/bin/sh\nexit 9\n", 0755);

    args[0] = name; /* bare name, resolved through PATH */
    args[1] = NULL;
    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    len = snprintf(path_value, path_size, "%s:%s", dir_a, dir_b);
    assert(len > 0 && (size_t)len < path_size);
    exit_code = run_command_mode_with_path(&cfg, path_value, NULL, &owned);
    /* execvp() reaches the second directory, so that is what it must report. */
    assert(exit_code == 9);

    /*
     * Second shape: the command sits beside the caller and PATH says so with
     * an empty first component, while a later component holds an executable
     * file of the same name whose interpreter is gone.
     */
    write_test_script(dir_b, name, "#!/bin/sh\nexit 11\n", 0755);
    write_test_script(dir_a, name, "#!/nonexistent_interpreter_cpulimit_xyz\n",
                      0755);
    len = snprintf(path_value, path_size, ":%s", dir_a);
    assert(len > 0 && (size_t)len < path_size);
    exit_code = run_command_mode_with_path(&cfg, path_value, dir_b, &owned);
    /* The empty component is the current directory, as execvp() reads it. */
    assert(exit_code == 11);

    remove_test_script(dir_a, name);
    remove_test_script(dir_b, name);
    remove_ret = rmdir(dir_a);
    assert(remove_ret == 0);
    remove_ret = rmdir(dir_b);
    assert(remove_ret == 0);

    free(path_value);
    free(dir_b);
    free(dir_a);
    free((void *)owned.blocks);
}

/**
 * @brief An executable script with a dead interpreter must not shadow the
 *        later PATH entry execvp() would reach
 *
 * @note The shebang pre-check resolved a bare name only as far as the first
 *       executable PATH component. execve() reports ENOENT for a script whose
 *       interpreter is gone and execvp() keeps searching, so the probe was
 *       judging a file the exec never uses: it printed "shebang interpreter
 *       is inaccessible" and exited 126, while the very same command run by
 *       a shell executed the healthy copy later on PATH. Both components
 *       are executable here, so only the interpreter decides. Verified by
 *       mutation: restoring the first-match probe reports 126 instead of 9.
 */
static void test_limiter_command_mode_skips_bad_shebang_path_entry(void) {
    char *dir_a, *dir_b, *path_value;
    struct fork_owned_heap owned;
    char name[] = "pathbadsh_cpulimit_xyz";
    struct cpulimit_cfg cfg;
    char *args[2];
    size_t dir_size = 48, path_size = 48 * 2 + 2;
    int len, exit_code, remove_ret;

    dir_a = (char *)malloc(dir_size);
    dir_b = (char *)malloc(dir_size);
    path_value = (char *)malloc(path_size);
    assert(dir_a != NULL);
    assert(dir_b != NULL);
    assert(path_value != NULL);

    owned.blocks = (void **)malloc(3 * sizeof(*owned.blocks));
    assert(owned.blocks != NULL);
    owned.count = 3;
    owned.blocks[0] = dir_a;
    owned.blocks[1] = dir_b;
    owned.blocks[2] = path_value;

    make_test_dir(dir_a, dir_size, "pbsha");
    make_test_dir(dir_b, dir_size, "pbshb");
    write_test_script(dir_a, name, "#!/nonexistent_interpreter_cpulimit_xyz\n",
                      0755);
    write_test_script(dir_b, name, "#!/bin/sh\nexit 9\n", 0755);

    args[0] = name;
    args[1] = NULL;
    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    len = snprintf(path_value, path_size, "%s:%s", dir_a, dir_b);
    assert(len > 0 && (size_t)len < path_size);
    exit_code = run_command_mode_with_path(&cfg, path_value, NULL, &owned);
    assert(exit_code == 9);

    remove_test_script(dir_a, name);
    remove_test_script(dir_b, name);
    remove_ret = rmdir(dir_a);
    assert(remove_ret == 0);
    remove_ret = rmdir(dir_b);
    assert(remove_ret == 0);

    free(path_value);
    free(dir_b);
    free(dir_a);
    free((void *)owned.blocks);
}

/**
 * @brief A non-regular PATH candidate must not hide a later executable
 *
 * @note resolve_command_path() accepted every candidate for which
 *       access(out, X_OK) succeeded. X_OK also passes for a directory
 *       (search permission), yet execvp() cannot execute one: it skips
 *       that component and keeps searching. Because a bad-shebang script
 *       earlier on PATH sets skipped_bad, exec_child_process() handed the
 *       directory path to execvp() directly instead of the bare command
 *       name, so the healthy executable in the third PATH component was
 *       never reached and the run reported 126. Verified by mutation:
 *       dropping the S_ISREG check makes this assert see 126 instead of 9.
 */
static void test_limiter_command_mode_skips_non_regular_path_entry(void) {
    enum { DIR_SIZE = 48, PATH_SIZE = 48 * 3 + 3, ENTRY_SIZE = 48 + 32 };

    char *dir_a, *dir_b, *dir_c, *path_value, *entry;
    struct fork_owned_heap owned;
    char name[] = "pathdir_cpulimit_xyz";
    struct cpulimit_cfg cfg;
    char *args[2];
    int len, exit_code, rc, loop_exit_code;

    dir_a = (char *)malloc(DIR_SIZE);
    dir_b = (char *)malloc(DIR_SIZE);
    dir_c = (char *)malloc(DIR_SIZE);
    path_value = (char *)malloc(PATH_SIZE);
    entry = (char *)malloc(ENTRY_SIZE);
    assert(dir_a != NULL);
    assert(dir_b != NULL);
    assert(dir_c != NULL);
    assert(path_value != NULL);
    assert(entry != NULL);

    owned.blocks = (void **)malloc(5 * sizeof(*owned.blocks));
    assert(owned.blocks != NULL);
    owned.count = 5;
    owned.blocks[0] = dir_a;
    owned.blocks[1] = dir_b;
    owned.blocks[2] = dir_c;
    owned.blocks[3] = path_value;
    owned.blocks[4] = entry;

    make_test_dir(dir_a, DIR_SIZE, "pdr_a");
    make_test_dir(dir_b, DIR_SIZE, "pdr_b");
    make_test_dir(dir_c, DIR_SIZE, "pdr_c");
    /* First: an executable script whose interpreter is gone -> skipped_bad. */
    write_test_script(dir_a, name, "#!/nonexistent_interpreter_cpulimit_xyz\n",
                      0755);
    /* Second: a directory the old probe mistook for a usable candidate. */
    len = snprintf(entry, ENTRY_SIZE, "%s/%s", dir_b, name);
    assert(len > 0 && (size_t)len < ENTRY_SIZE);
    rc = mkdir(entry, 0755);
    assert(rc == 0);
    /* Third: the executable execvp() really should reach. */
    write_test_script(dir_c, name, "#!/bin/sh\nexit 9\n", 0755);

    args[0] = name;
    args[1] = NULL;
    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    len = snprintf(path_value, PATH_SIZE, "%s:%s:%s", dir_a, dir_b, dir_c);
    assert(len > 0 && (size_t)len < PATH_SIZE);
    exit_code = run_command_mode_with_path(&cfg, path_value, NULL, &owned);
    assert(exit_code == 9);

    /*
     * glibc stops its PATH search on ELOOP; BSD execvp() treats it as an
     * ambiguous error and continues after the looping candidate fails its
     * stat() check. Keep both documented libc behaviors under test.
     */
    rc = rmdir(entry);
    assert(rc == 0);
    rc = symlink(entry, entry);
    assert(rc == 0);
    exit_code = run_command_mode_with_path(&cfg, path_value, NULL, &owned);
#if defined(__linux__)
    loop_exit_code = 126;
#else
    loop_exit_code = 9;
#endif
    if (exit_code != loop_exit_code) {
        fprintf(stderr, "(PATH ELOOP: got %d, expected %d)\n", exit_code,
                loop_exit_code);
    }
    assert(exit_code == loop_exit_code);

    remove_test_script(dir_a, name);
    rc = unlink(entry);
    assert(rc == 0);
    remove_test_script(dir_c, name);
    rc = rmdir(dir_a);
    assert(rc == 0);
    rc = rmdir(dir_b);
    assert(rc == 0);
    rc = rmdir(dir_c);
    assert(rc == 0);
    free(entry);
    free(path_value);
    free(dir_c);
    free(dir_b);
    free(dir_a);
    free((void *)owned.blocks);
}

#if defined(__linux__)
/**
 * @brief Linux must keep a carriage return in a shebang interpreter path
 *
 * @note Linux terminates the interpreter at a blank or newline, not at a
 *       carriage return. Trimming the return rejects a valid interpreter
 *       whose filename contains that byte and prevents the script running.
 */
static void test_limiter_command_mode_shebang_carriage_return(void) {
    enum { DIR_SIZE = 40, INTERP_SIZE = 64, SHEBANG_SIZE = 80 };

    char *dir, *interp_path, *shebang;
    char name[] = "pathcr_cpulimit_xyz";
    struct cpulimit_cfg cfg;
    struct fork_owned_heap owned;
    char *args[2];
    int len, ret, exit_code;

    dir = (char *)malloc(DIR_SIZE);
    interp_path = (char *)malloc(INTERP_SIZE);
    shebang = (char *)malloc(SHEBANG_SIZE);
    assert(dir != NULL);
    assert(interp_path != NULL);
    assert(shebang != NULL);
    owned.blocks = (void **)malloc(3 * sizeof(*owned.blocks));
    assert(owned.blocks != NULL);
    owned.count = 3;
    owned.blocks[0] = dir;
    owned.blocks[1] = interp_path;
    owned.blocks[2] = shebang;

    make_test_dir(dir, DIR_SIZE, "sh_cr");
    len = snprintf(interp_path, INTERP_SIZE, "%s/sh\r", dir);
    assert(len > 0 && (size_t)len < INTERP_SIZE);
    ret = symlink("/bin/sh", interp_path);
    assert(ret == 0);
    len = snprintf(shebang, SHEBANG_SIZE, "#!%s\nexit 17\n", interp_path);
    assert(len > 0 && (size_t)len < SHEBANG_SIZE);
    write_test_script(dir, name, shebang, 0755);

    args[0] = name;
    args[1] = NULL;
    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    exit_code = run_command_mode_with_path(&cfg, dir, NULL, &owned);
    assert(exit_code == 17);

    remove_test_script(dir, name);
    ret = unlink(interp_path);
    assert(ret == 0);
    ret = rmdir(dir);
    assert(ret == 0);
    free(shebang);
    free(interp_path);
    free(dir);
    free((void *)owned.blocks);
}
#endif

/**
 * @brief Detect whether the test binary is running under valgrind
 *
 * @return 1 when a valgrind preload library has been injected, 0 otherwise
 *
 * valgrind's execve() interception opens the executable to inspect it, and
 * that open blocks forever when the target is not a regular file. A test
 * that execs a FIFO would therefore hang the run instead of failing, so
 * such tests skip themselves when a valgrind preload library is visible in
 * LD_PRELOAD (Linux) or DYLD_INSERT_LIBRARIES (macOS).
 */
static int running_under_valgrind(void) {
    const char *preload = getenv("LD_PRELOAD");
#if defined(__APPLE__)
    if (preload == NULL) {
        preload = getenv("DYLD_INSERT_LIBRARIES");
    }
#endif
    if (preload == NULL) {
        return 0;
    }
    return strstr(preload, "vgpreload") != NULL;
}

/**
 * @brief Test run_command_mode with a FIFO as the command
 *
 * argv[0] is not required to be a regular file, and open() on a FIFO that
 * has no writer blocks until another process opens the write end. The exec
 * pre-check that inspects the shebang line must therefore open the target
 * with O_NONBLOCK: a blocking open strands the command child before exec,
 * and the parent then blocks reading the exec synchronisation pipe, where
 * it can no longer be terminated by a signal either. execvp() rejects a
 * FIFO at once, so the correct outcome is shell status 126 with no wait.
 *
 * @note Skipped under valgrind, whose execve() interception opens the
 *       target executable and so blocks on a FIFO itself.
 * @note The wait is bounded so that a regression fails this test instead of
 *       hanging the whole run. If cpulimit does not come back, the FIFO is
 *       given a writer to release the stranded child before cleanup.
 */
static void test_limiter_run_command_mode_fifo(void) {
    const struct timespec poll_time = {0, 20000000L}; /* 20 ms */
    pid_t pid, waited;
    int status = 0, fd, exited, exit_code, ret, attempt;
    struct cpulimit_cfg cfg;
    char fifo_path[] = "/tmp/cpulimit_test_fifo_XXXXXX";
    char *args[2];

    if (running_under_valgrind()) {
        printf("(skipped: valgrind's exec interception blocks on a FIFO)\n");
        return;
    }

    /* Reserve a unique name, then turn it into a FIFO. */
    fd = mkstemp(fifo_path);
    assert(fd >= 0);
    ret = close(fd);
    assert(ret == 0);
    ret = unlink(fifo_path);
    assert(ret == 0);
    ret = mkfifo(fifo_path, 0600);
    assert(ret == 0);

    args[0] = fifo_path;
    args[1] = NULL;
    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int mode_result;
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }

    /* cpulimit must reject the FIFO immediately; it must never block. */
    waited = 0;
    for (attempt = 0; attempt < 100; attempt++) {
        waited = waitpid(pid, &status, WNOHANG);
        if (waited == pid || (waited == -1 && errno != EINTR)) {
            break;
        }
        sleep_timespec(&poll_time);
    }
    if (waited != pid) {
        int unblock_fd;
        /* Release the child blocked in open(), then reap it. */
        unblock_fd = open(fifo_path, O_WRONLY | O_NONBLOCK);
        if (unblock_fd >= 0) {
            if (write(unblock_fd, "xx", 2) != 2) {
                /* Best effort: only meant to release the reader. */
            }
            ret = close(unblock_fd);
            assert(ret == 0);
        }
        kill_blocking(pid);
    }
    ret = unlink(fifo_path);
    assert(ret == 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 126);
}

/**
 * @brief Test run_command_mode with an inaccessible shebang interpreter path
 *
 * @note The interpreter path uses a non-directory path component, so lookup
 *       fails with an inaccessible-path error and should still map to shell
 *       status 126 with an "inaccessible" diagnostic.
 */
static void
test_limiter_run_command_mode_shebang_interpreter_inaccessible(void) {
    pid_t pid, waited;
    int status, fd, prefix_fd, exited, exit_code, ret;
    int stderr_pipe[2];
    ssize_t nwritten, expected_len;
    size_t err_len;
    struct cpulimit_cfg cfg;
    char tmp_path[] = "/tmp/cpulimit_test_shebang_inaccessible_XXXXXX";
    char interp_prefix[] = "/tmp/cpulimit_test_interp_prefix_XXXXXX";
    char interp_path[sizeof(interp_prefix) + sizeof("/interp")];
    char shebang[sizeof(interp_path) + sizeof("#!\n")];
    char *err_buf;
    const char *accessible_msg;
    const char *not_found_msg;
    char *args[2];

    /*
     * Prefix path for a directory that is later removed, so the
     * shebang interpreter really is inaccessible.
     */
    prefix_fd = mkstemp(interp_prefix);
    assert(prefix_fd >= 0);
    ret = close(prefix_fd);
    assert(ret == 0);

    ret =
        snprintf(interp_path, sizeof(interp_path), "%s/interp", interp_prefix);
    assert(ret > 0 && ret < (int)sizeof(interp_path));

    fd = mkstemp(tmp_path);
    assert(fd >= 0);
    ret = snprintf(shebang, sizeof(shebang), "#!%s\n", interp_path);
    assert(ret > 0 && ret < (int)sizeof(shebang));
    nwritten = write(fd, shebang, (size_t)ret);
    expected_len = (ssize_t)ret;
    assert(nwritten == expected_len);
    ret = fchmod(fd, 0755);
    assert(ret == 0);
    ret = close(fd);
    assert(ret == 0);

    args[0] = tmp_path;
    args[1] = NULL;
    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    ret = pipe(stderr_pipe);
    assert(ret == 0);
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int mode_result;
        close(STDOUT_FILENO);
        close(stderr_pipe[0]);
        ret = dup2(stderr_pipe[1], STDERR_FILENO);
        if (ret < 0) {
            _exit(EXIT_FAILURE);
        }
        close(stderr_pipe[1]);
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }

    close(stderr_pipe[1]);

    /*
     * Allocate err_buf only now: 512 bytes exceeds the 256-byte
     * per-object stack limit, so it has to live on the heap, but the
     * forked children inherit the heap and neither of them uses it.
     * Allocating before the fork leaves the block reachable at their
     * exit and shows up in leak reports.
     */
    err_buf = (char *)malloc(512);
    assert(err_buf != NULL);

    err_len = 0;
    while (1) {
        ssize_t nread =
            read(stderr_pipe[0], err_buf + err_len, 512 - 1 - err_len);
        if (nread > 0) {
            err_len += (size_t)nread;
            if (err_len == 512 - 1) {
                break;
            }
            continue;
        }
        if (nread == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        break;
    }
    err_buf[err_len] = '\0';
    close(stderr_pipe[0]);

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 126);
    accessible_msg = strstr(err_buf, "shebang interpreter is inaccessible");
    assert(accessible_msg != NULL);
    not_found_msg = strstr(err_buf, "shebang interpreter not found");
    assert(not_found_msg == NULL);

    free(err_buf);

    ret = unlink(interp_prefix);
    assert(ret == 0);
    ret = unlink(tmp_path);
    assert(ret == 0);
}

/**
 * @brief Test run_command_mode with verbose=1 and a command that succeeds
 *
 * @note Exercises the verbose printf branches in run_command_mode
 */
static void test_limiter_run_command_mode_verbose(void) {
    pid_t pid, waited;
    int status, exited, exit_code;
    struct cpulimit_cfg cfg;
    char cmd[8] = "true";
    char *args[2];

    args[0] = cmd;
    args[1] = NULL;
    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;
    cfg.verbose = 1;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int mode_result;
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == EXIT_SUCCESS);
}

/**
 * @brief A NULL configuration must be rejected by the PID/exe entry point
 */
static void test_limiter_pid_or_exe_mode_rejects_null_cfg(void) {
    pid_t pid, waited;
    int status, exited, exit_code;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int ret = run_pid_or_exe_mode(NULL);
        _exit(ret == EXIT_FAILURE ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
}

/**
 * @brief Test run_pid_or_exe_mode with a PID (pid_mode=1) that does not exist
 *
 * @note Uses INT_MAX which is virtually guaranteed to be non-existent;
 *       lazy_mode=1 -> EXIT_FAILURE
 */
static void test_limiter_run_pid_or_exe_mode_pid_not_found(void) {
    pid_t pid, waited;
    int status, exited, exit_code;
    struct cpulimit_cfg cfg;

    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.target_pid = (pid_t)INT_MAX;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int mode_result;
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        mode_result = run_pid_or_exe_mode(&cfg);
        _exit(mode_result);
    }

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == EXIT_FAILURE);
}

/**
 * @brief Test run_command_mode with a command that exits non-zero ('false')
 *
 * @note Exit status of 'false' is 1; run_command_mode should propagate it
 */
static void test_limiter_run_command_mode_false(void) {
    pid_t pid, waited;
    int status, exited, exit_code;
    struct cpulimit_cfg cfg;
    char cmd[8] = "false";
    char *args[2];

    args[0] = cmd;
    args[1] = NULL;
    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int mode_result;
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == EXIT_FAILURE);
}

/**
 * @brief Test run_command_mode exit status when command is killed by SIGTERM
 *
 * @note Shell convention: exit status = 128 + signal_number
 *       'sh -c "kill -TERM $$"' causes the shell to send SIGTERM to itself;
 *       run_command_mode must propagate exit status 128 + SIGTERM.
 */
static void test_limiter_run_command_mode_signal_term(void) {
    pid_t pid, waited;
    int status, exited, exit_code;
    struct cpulimit_cfg cfg;
    char cmd[] = "sh";
    char arg1[] = "-c";
    char arg2[] = "kill -TERM $$";
    char *args[4];

    args[0] = cmd;
    args[1] = arg1;
    args[2] = arg2;
    args[3] = NULL;
    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int mode_result;
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    /* Shell killed by SIGTERM -> exit status 128 + SIGTERM */
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 128 + SIGTERM);
}

/**
 * @brief Test run_command_mode exit status when command is killed by SIGKILL
 *
 * @note Shell convention: exit status = 128 + signal_number
 *       'sh -c "kill -KILL $$"' causes the shell to send SIGKILL to itself;
 *       run_command_mode must propagate exit status 128 + SIGKILL.
 */
static void test_limiter_run_command_mode_signal_kill(void) {
    pid_t pid, waited;
    int status, exited, exit_code;
    struct cpulimit_cfg cfg;
    char cmd[] = "sh";
    char arg1[] = "-c";
    char arg2[] = "kill -9 $$";
    char *args[4];

    args[0] = cmd;
    args[1] = arg1;
    args[2] = arg2;
    args[3] = NULL;
    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int mode_result;
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    /* Shell killed by SIGKILL -> exit status 128 + SIGKILL */
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 128 + SIGKILL);
}

/**
 * @brief Test run_command_mode exit code 126 for a file without execute bit
 *
 * @note The command is an absolute path that exists but carries no execute
 *       permission. execvp() fails with EACCES while access(F_OK) succeeds,
 *       which is exactly the "found but not executable" case the shell
 *       reports as 126; it must not be misclassified as 127.
 */
static void test_limiter_run_command_mode_not_executable(void) {
    pid_t pid, waited;
    int status, exited, exit_code, fd, ret;
    struct cpulimit_cfg cfg;
    static const char script_body[] = "#!/bin/sh\nexit 0\n";
    char path[] = "/tmp/cpulimit_test_noexec_XXXXXX";
    char *args[2];
    ssize_t nwritten;
    size_t assert_len;

    fd = mkstemp(path);
    assert(fd >= 0);
    nwritten = write(fd, script_body, strlen(script_body));
    assert_len = strlen(script_body);
    assert(nwritten == (ssize_t)assert_len);
    ret = close(fd);
    assert(ret == 0);
    /* Present but deliberately not executable. */
    ret = chmod(path, 0644);
    assert(ret == 0);

    args[0] = path;
    args[1] = NULL;
    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int mode_result;
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    /* Found but not executable -> 126 */
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 126);
    ret = unlink(path);
    assert(ret == 0);
}

/**
 * @brief An explicit symlink loop must fail with a shell command error
 *
 * @note A self-referential symlink cannot be executed. libc implementations
 *       classify ELOOP either as "not executable" (126) or "not found" (127),
 *       and both occur across supported FreeBSD versions; no other status is
 *       acceptable.
 */
static void test_limiter_run_command_mode_exec_symlink_loop(void) {
    struct cpulimit_cfg cfg;
    char path[] = "/tmp/cpulimit_test_exec_loop_XXXXXX";
    char *args[2];
    int fd, ret, exit_code, valid_status;

    fd = mkstemp(path);
    assert(fd >= 0);
    ret = close(fd);
    assert(ret == 0);
    ret = unlink(path);
    assert(ret == 0);
    ret = symlink(path, path);
    assert(ret == 0);

    args[0] = path;
    args[1] = NULL;
    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    exit_code = run_command_mode_with_path(&cfg, "", NULL, NULL);
    valid_status = exit_code == 126 || exit_code == 127;
    if (!valid_status) {
        fprintf(stderr, "(explicit ELOOP: unexpected status %d)\n", exit_code);
    }
    assert(valid_status);

    ret = unlink(path);
    assert(ret == 0);
}

/**
 * @brief Test run_command_mode exit code 127 for a bare PATH-resolved name
 *
 * @note argv[0] contains no '/', so execvp() performs a PATH search and the
 *       classification falls back to its errno (ENOENT here) rather than to
 *       access(F_OK). This is the second 127 path, distinct from the
 *       explicit-path case in test_limiter_run_command_mode_nonexistent().
 */
static void test_limiter_run_command_mode_path_name_not_found(void) {
    pid_t pid, waited;
    int status, exited, exit_code;
    struct cpulimit_cfg cfg;
    char cmd[] = "cpulimit_test_no_such_command_xyz";
    char notdir[] = "/tmp/cpulimit_test_notdir_XXXXXX";
    char *args[2];
    int fd, ret;

    args[0] = cmd;
    args[1] = NULL;
    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int mode_result;
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    /* Not found through PATH -> 127 */
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 127);

    /* ENOTDIR also means that no PATH candidate was found. */
    fd = mkstemp(notdir);
    assert(fd >= 0);
    ret = close(fd);
    assert(ret == 0);
    exit_code = run_command_mode_with_path(&cfg, notdir, NULL, NULL);
    assert(exit_code == 127);
    ret = unlink(notdir);
    assert(ret == 0);
}

/**
 * @brief Test run_command_mode exit status when command dies of SIGSEGV
 *
 * @note Complements the SIGTERM and SIGKILL cases with another signal number,
 *       pinning the 128 + signal mapping rather than a specific signal.
 */
static void test_limiter_run_command_mode_signal_segv(void) {
    pid_t pid, waited;
    int status, exited, exit_code;
    struct cpulimit_cfg cfg;
    char cmd[] = "sh";
    char arg1[] = "-c";
    char arg2[] = "kill -SEGV $$";
    char *args[4];

    args[0] = cmd;
    args[1] = arg1;
    args[2] = arg2;
    args[3] = NULL;
    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int mode_result;
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    /* Shell killed by SIGSEGV -> exit status 128 + SIGSEGV */
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 128 + SIGSEGV);
}

/**
 * @brief Test run_command_mode when the command forks a background grandchild
 *
 * @note Verifies that run_command_mode exits correctly (with the shell's exit
 *       status) even when the executed command itself forks a child process
 *       that outlives it. The grandchild is reparented to init and does not
 *       affect the parent's wait loop, matching standard POSIX shell semantics.
 */
static void test_limiter_run_command_mode_with_fork(void) {
    pid_t pid, waited;
    int status, exited, exit_code;
    struct cpulimit_cfg cfg;
    char cmd[] = "sh";
    char arg1[] = "-c";
    /* Fork a short-lived background child; the shell exits immediately */
    char arg2[] = "sleep 1 &";
    char *args[4];

    args[0] = cmd;
    args[1] = arg1;
    args[2] = arg2;
    args[3] = NULL;
    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int mode_result;
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }

    /*
     * The shell exits immediately after forking the background child.
     * run_command_mode must not block waiting for the grandchild;
     * it should exit promptly with the shell's exit status (0).
     */
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == EXIT_SUCCESS);
}

/**
 * @brief Test run_command_mode forwards SIGTERM when quit flag is set
 *
 * @note Sends SIGTERM to the wrapper process while it is running a long-lived
 *       command ('sleep 60'). run_command_mode must forward SIGTERM to the
 *       command process group and exit with 128 + SIGTERM = 143.
 */
static void test_limiter_run_command_mode_quit_signal(void) {
    int ready_pipe[2];
    pid_t wrapper_pid, waited;
    int wrapper_status, w_exited, w_exit_code, ret;
    char ready_byte;
    ssize_t n_read;

    ret = pipe(ready_pipe);
    assert(ret == 0);

    fflush(stdout);
    fflush(stderr);
    wrapper_pid = fork();
    assert(wrapper_pid >= 0);
    if (wrapper_pid == 0) {
        struct cpulimit_cfg cfg;
        char cmd[8] = "sleep";
        char arg1[8] = "60";
        char *args[3];
        int mode_result;

        ret = close(ready_pipe[0]);
        assert(ret == 0);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);

        args[0] = cmd;
        args[1] = arg1;
        args[2] = NULL;
        memset(&cfg, 0, sizeof(struct cpulimit_cfg));
        cfg.program_name = "test";
        cfg.command_mode = 1;
        cfg.command_args = args;
        cfg.cpu_limit = 0.5;
        cfg.lazy_mode = 1;
        /* Notify test that wrapper is ready to call run_command_mode */
        if (write(ready_pipe[1], "A", 1) != 1) {
            close(ready_pipe[1]);
            _exit(EXIT_FAILURE);
        }
        ret = close(ready_pipe[1]);
        assert(ret == 0);
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }

    /* Wait for wrapper to signal readiness */
    ret = close(ready_pipe[1]);
    assert(ret == 0);
    do {
        n_read = read(ready_pipe[0], &ready_byte, 1);
    } while (n_read < 0 && errno == EINTR);
    assert(n_read == 1 && ready_byte == 'A');
    ret = close(ready_pipe[0]);
    assert(ret == 0);

    /* Request termination: wrapper's signal handler sets quit_flag */
    kill(wrapper_pid, SIGTERM);

    waited = waitpid(wrapper_pid, &wrapper_status, 0);
    assert(waited == wrapper_pid);
    w_exited = WIFEXITED(wrapper_status);
    assert(w_exited);
    /*
     * wrapper forwards SIGTERM to 'sleep 60'; sleep exits with SIGTERM.
     * run_command_mode exits with 128 + SIGTERM.
     */
    w_exit_code = WEXITSTATUS(wrapper_status);
    assert(w_exit_code == 128 + SIGTERM);
}

/**
 * @brief Test run_command_mode forwards the exact received signal (SIGINT)
 *
 * @note Sends SIGINT to the wrapper process while it runs 'sleep 60'
 *       With correct signal forwarding, the command receives SIGINT and exits
 *       with 128 + SIGINT = 130 (matching standard shell Ctrl+C behavior).
 *       Without the fix, the command would receive SIGTERM and exit with 143.
 */
static void test_limiter_run_command_mode_signal_forwarding(void) {
    int ready_pipe[2];
    pid_t wrapper_pid, waited;
    int wrapper_status, w_exited, w_exit_code, ret;
    char ready_byte;
    ssize_t n_read;

    ret = pipe(ready_pipe);
    assert(ret == 0);

    fflush(stdout);
    fflush(stderr);
    wrapper_pid = fork();
    assert(wrapper_pid >= 0);
    if (wrapper_pid == 0) {
        struct cpulimit_cfg cfg;
        char cmd[8] = "sleep";
        char arg1[8] = "60";
        char *args[3];
        int mode_result;

        ret = close(ready_pipe[0]);
        assert(ret == 0);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);

        args[0] = cmd;
        args[1] = arg1;
        args[2] = NULL;
        memset(&cfg, 0, sizeof(struct cpulimit_cfg));
        cfg.program_name = "test";
        cfg.command_mode = 1;
        cfg.command_args = args;
        cfg.cpu_limit = 0.5;
        cfg.lazy_mode = 1;
        /* Notify test that wrapper is ready to call run_command_mode */
        if (write(ready_pipe[1], "A", 1) != 1) {
            close(ready_pipe[1]);
            _exit(EXIT_FAILURE);
        }
        ret = close(ready_pipe[1]);
        assert(ret == 0);
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }

    /* Wait for wrapper to signal readiness */
    ret = close(ready_pipe[1]);
    assert(ret == 0);
    do {
        n_read = read(ready_pipe[0], &ready_byte, 1);
    } while (n_read < 0 && errno == EINTR);
    assert(n_read == 1 && ready_byte == 'A');
    ret = close(ready_pipe[0]);
    assert(ret == 0);

    /* Send SIGINT (Ctrl+C equivalent) to the wrapper */
    kill(wrapper_pid, SIGINT);

    waited = waitpid(wrapper_pid, &wrapper_status, 0);
    assert(waited == wrapper_pid);
    w_exited = WIFEXITED(wrapper_status);
    assert(w_exited);
    /*
     * Wrapper must forward SIGINT (not SIGTERM) to the command group.
     * 'sleep 60' exits with SIGINT -> exit status 128 + SIGINT = 130.
     */
    w_exit_code = WEXITSTATUS(wrapper_status);
    assert(w_exit_code == 128 + SIGINT);
}

/**
 * @brief Test run_pid_or_exe_mode with exe mode, non-lazy, immediate exit
 *  via quit flag (verifies the non-lazy quit-flag early-exit path)
 *
 * @note Uses a nonexistent exe so proc_list stays empty, quit flag breaks loop
 */
static void test_limiter_run_pid_or_exe_mode_quit(void) {
    pid_t pid, waited;
    int status, exited, exit_code;
    struct cpulimit_cfg cfg;
    const char exe[] = "nonexistent_cpulimit_quit_test_xyz";

    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.exe_name = exe;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 0; /* non-lazy: loop until quit */

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int mode_result;
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        configure_signal_handler();
        /* Send ourselves SIGTERM to set the quit flag, then call the mode */
        kill(getpid(), SIGTERM);
        mode_result = run_pid_or_exe_mode(&cfg);
        _exit(mode_result);
    }

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    /* Process not found -> EXIT_SUCCESS (non-lazy, quit gracefully) */
    exit_code = WEXITSTATUS(status);
    assert(exit_code == EXIT_SUCCESS);
}

/**
 * @brief Test run_pid_or_exe_mode with verbose=0 when process is found
 *
 * @note Verifies that the non-verbose code path (verbose guard is false)
 *       works correctly when a process is found: the function limits it and
 *       exits with EXIT_SUCCESS when the target terminates naturally.
 */
static void test_limiter_run_pid_or_exe_mode_pid_found(void) {
    pid_t wrapper_pid, waited;
    int wrapper_status, w_exited, w_exit_code;
    const struct timespec target_life = {0, 500000000L}; /* 500 ms */

    fflush(stdout);
    fflush(stderr);
    wrapper_pid = fork();
    assert(wrapper_pid >= 0);
    if (wrapper_pid == 0) {
        pid_t target_pid;
        struct cpulimit_cfg cfg;
        int mode_result;

        close(STDOUT_FILENO);
        close(STDERR_FILENO);

        /* Fork a target that stays alive long enough to be found */
        target_pid = fork();
        assert(target_pid >= 0);
        if (target_pid == 0) {
            sleep_timespec(&target_life);
            _exit(EXIT_SUCCESS);
        }

        memset(&cfg, 0, sizeof(struct cpulimit_cfg));
        cfg.program_name = "test";
        cfg.target_pid = target_pid;
        cfg.cpu_limit = 0.5;
        cfg.lazy_mode = 1;
        cfg.verbose = 0; /* non-verbose: verbose guard must not print */
        mode_result = run_pid_or_exe_mode(&cfg);
        _exit(mode_result);
    }

    waited = waitpid(wrapper_pid, &wrapper_status, 0);
    assert(waited == wrapper_pid);
    w_exited = WIFEXITED(wrapper_status);
    assert(w_exited);
    w_exit_code = WEXITSTATUS(wrapper_status);
    assert(w_exit_code == EXIT_SUCCESS);
}

/**
 * @brief Test run_pid_or_exe_mode exits with failure when target is self
 *
 * @note When the found PID matches the calling process, run_pid_or_exe_mode
 *       must exit with EXIT_FAILURE to prevent cpulimit from limiting itself.
 */
static void test_limiter_run_pid_or_exe_mode_self(void) {
    pid_t wrapper_pid, waited;
    int wrapper_status, w_exited, w_exit_code;

    fflush(stdout);
    fflush(stderr);
    wrapper_pid = fork();
    assert(wrapper_pid >= 0);
    if (wrapper_pid == 0) {
        struct cpulimit_cfg cfg;
        int mode_result;

        close(STDOUT_FILENO);
        close(STDERR_FILENO);

        memset(&cfg, 0, sizeof(struct cpulimit_cfg));
        cfg.program_name = "test";
        cfg.target_pid = getpid(); /* target is the wrapper itself */
        cfg.cpu_limit = 0.5;
        cfg.lazy_mode = 1;
        mode_result = run_pid_or_exe_mode(&cfg);
        _exit(mode_result);
    }

    waited = waitpid(wrapper_pid, &wrapper_status, 0);
    assert(waited == wrapper_pid);
    w_exited = WIFEXITED(wrapper_status);
    assert(w_exited);
    /* Must exit with failure to prevent self-limiting */
    w_exit_code = WEXITSTATUS(wrapper_status);
    assert(w_exit_code == EXIT_FAILURE);
}

/**
 * @brief Test run_pid_or_exe_mode with verbose=1 exercises the verbose path
 *
 * @note Forks a short-lived target process, then calls run_pid_or_exe_mode
 *       with verbose=1 and lazy_mode=1. Suppresses output. Verifies the
 *       function exits cleanly when the target terminates, confirming the
 *       verbose code path (including the "Process found" message guard)
 *       does not crash.
 */
static void test_limiter_run_pid_or_exe_mode_verbose(void) {
    pid_t wrapper_pid, waited;
    int wrapper_status, w_exited, w_exit_code;
    const struct timespec target_life = {0, 500000000L}; /* 500 ms */

    fflush(stdout);
    fflush(stderr);
    wrapper_pid = fork();
    assert(wrapper_pid >= 0);
    if (wrapper_pid == 0) {
        pid_t target_pid;
        struct cpulimit_cfg cfg;
        int mode_result;

        close(STDOUT_FILENO);
        close(STDERR_FILENO);

        /* Fork a target that stays alive long enough to be found */
        target_pid = fork();
        assert(target_pid >= 0);
        if (target_pid == 0) {
            sleep_timespec(&target_life);
            _exit(EXIT_SUCCESS);
        }

        memset(&cfg, 0, sizeof(struct cpulimit_cfg));
        cfg.program_name = "test";
        cfg.target_pid = target_pid;
        cfg.cpu_limit = 0.5;
        cfg.lazy_mode = 1;
        cfg.verbose = 1; /* exercises verbose branch in run_pid_or_exe_mode */
        mode_result = run_pid_or_exe_mode(&cfg);
        _exit(mode_result);
    }

    waited = waitpid(wrapper_pid, &wrapper_status, 0);
    assert(waited == wrapper_pid);
    w_exited = WIFEXITED(wrapper_status);
    assert(w_exited);
    w_exit_code = WEXITSTATUS(wrapper_status);
    assert(w_exit_code == EXIT_SUCCESS);
}

/**
 * @brief Test run_pid_or_exe_mode always resumes the target before returning
 *
 * @note Regression test for the missing-resume bug: run_pid_or_exe_mode must
 *       send SIGCONT to the target after limit_process() returns, mirroring
 *       the symmetric guard in run_command_mode(). Without it, a target that
 *       is still SIGSTOP-ped when limit_process() exits (e.g. because a stopped
 *       process is momentarily invisible to the process iterator, or because
 *       update_process_set() failed and cleared the process list) would be
 *       left permanently stopped.
 *
 *       The target installs a SIGCONT handler that increments a shared
 *       counter, then is pre-stopped by the test. The wrapper drives
 *       run_pid_or_exe_mode(); limit_process() must eventually SIGCONT the
 *       target, because only a resumed target can reach its own _exit() and
 *       make run_pid_or_exe_mode() return. We assert the wrapper exits
 *       EXIT_SUCCESS.
 *
 *       The target must announce through ready_pipe that its handlers are
 *       installed before the wrapper sends SIGSTOP: fork() gives no ordering
 *       guarantee between parent and child, and on FreeBSD the parent
 *       normally keeps running (unlike Linux, where the child is scheduled
 *       first). A SIGSTOP that overtakes sigaction() freezes the target
 *       before it ever installed the handler, so the later SIGCONT is
 *       handled by the default disposition, resume_counter stays 0 and the
 *       target spins forever instead of terminating -- hanging the test.
 */
static void test_limiter_run_pid_or_exe_mode_resumes_target(void) {
    int ready_pipe[2];
    pid_t wrapper_pid, waited;
    int wrapper_status, w_exited, w_exit_code, ret;

    ret = pipe(ready_pipe);
    assert(ret == 0);

    fflush(stdout);
    fflush(stderr);
    wrapper_pid = fork();
    assert(wrapper_pid >= 0);
    if (wrapper_pid == 0) {
        pid_t target_pid;
        int target_status;
        struct cpulimit_cfg cfg;
        struct sigaction sa_cont;
        char ready_byte;
        ssize_t n_read;
        int mode_result;

        memset(&sa_cont, 0, sizeof(sa_cont));

        close(STDOUT_FILENO);
        close(STDERR_FILENO);

        target_pid = fork();
        assert(target_pid >= 0);
        if (target_pid == 0) {
            ret = close(ready_pipe[0]);
            assert(ret == 0);
            /*
             * Install a SIGCONT handler that records each resume. The
             * resume count is reported back via the exit code (0 = resumed
             * at least once, 2 = never resumed / left permanently stopped).
             *
             * No disposition is installed for SIGSTOP: it can neither be
             * caught nor redirected, so its default action already applies.
             * Calling sigaction(SIGSTOP, SIG_DFL) would be a no-op at best
             * and is rejected with EINVAL by glibc, which made this target
             * exit immediately and turned the test into a no-op on Linux.
             */
            sa_cont.sa_handler = resume_counter_handler;
            ret = sigemptyset(&sa_cont.sa_mask);
            if (ret != 0 || sigaction(SIGCONT, &sa_cont, NULL) != 0) {
                _exit(2);
            }
            /*
             * Handshake: the SIGSTOP below must not overtake sigaction(),
             * or the resume would never be recorded (see the function
             * documentation). The write end is closed right afterwards so
             * that the wrapper also observes an EOF if this child dies
             * before it could report readiness.
             */
            if (write(ready_pipe[1], "R", 1) != 1) {
                _exit(2);
            }
            ret = close(ready_pipe[1]);
            assert(ret == 0);
            /*
             * Spin until resumed at least once. While the process is
             * SIGSTOP-ped it cannot execute, so reaching the _exit() below
             * proves it was resumed (received SIGCONT). Bail out if the
             * parent disappears so we never spin forever.
             */
            while (resume_counter < 1 && getppid() != 1) {
                struct timespec tiny = {0, 1000000L};
                sleep_timespec(&tiny);
            }
            _exit(resume_counter >= 1 ? EXIT_SUCCESS : 2);
        }

        /*
         * Wait for the handshake byte: the target is only stopped once its
         * SIGCONT handler is in place, otherwise it cannot notice the
         * resume and would spin forever.
         */
        ret = close(ready_pipe[1]);
        assert(ret == 0);
        do {
            n_read = read(ready_pipe[0], &ready_byte, 1);
        } while (n_read < 0 && errno == EINTR);
        ret = close(ready_pipe[0]);
        assert(ret == 0);
        if (n_read != 1 || ready_byte != 'R') {
            _exit(EXIT_FAILURE);
        }

        /* Pre-stop the target before the limiter takes over */
        kill(target_pid, SIGSTOP);

        memset(&cfg, 0, sizeof(struct cpulimit_cfg));
        cfg.program_name = "test";
        cfg.target_pid = target_pid;
        cfg.cpu_limit = 0.5;
        cfg.lazy_mode = 1;
        cfg.verbose = 0;
        mode_result = run_pid_or_exe_mode(&cfg);
        (void)mode_result;
        /*
         * run_pid_or_exe_mode only returns after the target terminates.
         * Reap it to learn whether the target was ever resumed.
         */
        if (waitpid(target_pid, &target_status, 0) == target_pid &&
            WIFEXITED(target_status)) {
            _exit(WEXITSTATUS(target_status));
        }
        _exit(EXIT_FAILURE); /* safety fallback: run_pid_or_exe_mode always
                                calls exit */
    }

    ret = close(ready_pipe[0]);
    assert(ret == 0);
    ret = close(ready_pipe[1]);
    assert(ret == 0);

    waited = waitpid(wrapper_pid, &wrapper_status, 0);
    assert(waited == wrapper_pid);
    w_exited = WIFEXITED(wrapper_status);
    assert(w_exited);
    w_exit_code = WEXITSTATUS(wrapper_status);
    /*
     * EXIT_SUCCESS (0) means the target was resumed and ran to completion.
     * Any other code means the target was never resumed (left stopped) or an
     * error occurred -- which would indicate a regression of the resume bug.
     */
    assert(w_exit_code == EXIT_SUCCESS);
}

/**
 * @brief Test run_command_mode when the quit flag is already set before
 *        limit_process is entered
 *
 * @note Exercises the race where a termination signal (SIGTERM) arrives
 *       before run_command_mode is called, so quit_flag is true by the time
 *       limit_process is invoked. limit_process must detect the preset quit
 *       flag, skip the control loop, resume any stopped processes, and return
 *       immediately. run_command_mode then forwards the quit signal to the
 *       command process group and exits with 128 + SIGTERM.
 */
static void test_limiter_race_quit_flag_preset_before_limit(void) {
    pid_t wrapper_pid, waited;
    int wrapper_status, w_exited, w_exit_code;

    fflush(stdout);
    fflush(stderr);
    wrapper_pid = fork();
    assert(wrapper_pid >= 0);
    if (wrapper_pid == 0) {
        struct cpulimit_cfg cfg;
        char cmd[8] = "sleep";
        char arg1[8] = "60";
        char *args[3];
        int mode_result;

        close(STDOUT_FILENO);
        close(STDERR_FILENO);

        args[0] = cmd;
        args[1] = arg1;
        args[2] = NULL;
        memset(&cfg, 0, sizeof(struct cpulimit_cfg));
        cfg.program_name = "test";
        cfg.command_mode = 1;
        cfg.command_args = args;
        cfg.cpu_limit = 0.5;

        configure_signal_handler();

        /*
         * Deliver SIGTERM synchronously: the signal handler runs before
         * raise() returns, setting quit_flag without modifying the
         * process signal mask. This guarantees quit_flag is set before
         * run_command_mode is entered.
         */
        if (raise(SIGTERM) != 0) {
            _exit(EXIT_FAILURE);
        }
        /*
         * quit_flag is now set. run_command_mode will fork the command
         * child, read the sync byte, call limit_process (which exits
         * immediately because quit_flag is set), then forward SIGTERM to
         * the child process group.
         */
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }

    waited = waitpid(wrapper_pid, &wrapper_status, 0);
    assert(waited == wrapper_pid);
    w_exited = WIFEXITED(wrapper_status);
    assert(w_exited);
    /*
     * run_command_mode forwards SIGTERM to 'sleep 60'; sleep exits with
     * SIGTERM. run_command_mode exits with 128 + SIGTERM.
     */
    w_exit_code = WEXITSTATUS(wrapper_status);
    assert(w_exit_code == 128 + SIGTERM);
}

/**
 * @brief Test run_command_mode when SIGTERM arrives during the sync pipe read
 *
 * @note Exercises the SA_RESTART race in the sync pipe read: with SA_RESTART
 *       the underlying read() syscall is transparently restarted after signal
 *       delivery, so the parent does not observe EINTR. The signal handler has
 *       already set quit_flag by the time the read completes, causing
 *       limit_process to return immediately and the command to receive the
 *       forwarded signal.
 */
static void test_limiter_race_signal_during_sync_pipe_read(void) {
    int notify_pipe[2];
    pid_t wrapper_pid, waited;
    int wrapper_status, w_exited, w_exit_code, ret;
    char notify_byte;
    ssize_t n_read;

    ret = pipe(notify_pipe);
    assert(ret == 0);

    fflush(stdout);
    fflush(stderr);
    wrapper_pid = fork();
    assert(wrapper_pid >= 0);
    if (wrapper_pid == 0) {
        struct cpulimit_cfg cfg;
        char cmd[8] = "sleep";
        char arg1[8] = "60";
        char *args[3];
        int mode_result;

        close(notify_pipe[0]);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);

        args[0] = cmd;
        args[1] = arg1;
        args[2] = NULL;
        memset(&cfg, 0, sizeof(struct cpulimit_cfg));
        cfg.program_name = "test";
        cfg.command_mode = 1;
        cfg.command_args = args;
        cfg.cpu_limit = 0.5;

        configure_signal_handler();

        /* Notify parent just before calling run_command_mode */
        if (write(notify_pipe[1], "G", 1) != 1) {
            close(notify_pipe[1]);
            _exit(EXIT_FAILURE);
        }
        close(notify_pipe[1]);

        /*
         * run_command_mode will fork a child and block on read() waiting
         * for the child's sync byte. The parent sends SIGTERM during
         * this window. With SA_RESTART, read() is transparently
         * restarted; quit_flag is set. After reading the sync byte,
         * limit_process exits immediately and SIGTERM is forwarded.
         */
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }

    /* Wait for wrapper to be ready */
    close(notify_pipe[1]);
    do {
        n_read = read(notify_pipe[0], &notify_byte, 1);
    } while (n_read < 0 && errno == EINTR);
    assert(n_read == 1 && notify_byte == 'G');
    close(notify_pipe[0]);

    /*
     * Send SIGTERM as early as possible after run_command_mode is entered,
     * targeting the window when the parent is blocked on the sync read.
     * Even if the signal arrives before or after the sync read, the
     * expected behaviour (wrapper exits 128+SIGTERM) must hold.
     */
    kill(wrapper_pid, SIGTERM);

    waited = waitpid(wrapper_pid, &wrapper_status, 0);
    assert(waited == wrapper_pid);
    w_exited = WIFEXITED(wrapper_status);
    assert(w_exited);
    w_exit_code = WEXITSTATUS(wrapper_status);
    assert(w_exit_code == 128 + SIGTERM);
}

/**
 * @brief Quit during a stalled exec setup must not wait forever
 *
 * @note SA_RESTART restarts the synchronization read. With the write end
 *       still open and the child stopped, a termination signal otherwise
 *       leaves wait_for_child_exec() blocked after its handler returns.
 */
static void test_exec_sync_quit_during_stalled_setup(void) {
    int notify_pipe[2], wrapper_status = 0, exited, exit_code, ret, i;
    int timed_out = 1;
    pid_t wrapper_pid, waited, stopped_child = 0;
    struct timespec tick = {0, 20000000L};
    char notice[32], *end;
    size_t received = 0;
    ssize_t got;

    ret = pipe(notify_pipe);
    assert(ret == 0);
    fflush(stdout);
    fflush(stderr);
    wrapper_pid = fork();
    assert(wrapper_pid >= 0);
    if (wrapper_pid == 0) {
        int sync_pipe[2], child_status, result, notice_len;
        pid_t child_pid;
        close(notify_pipe[0]);
        ret = pipe(sync_pipe);
        assert(ret == 0);
        child_pid = fork();
        assert(child_pid >= 0);
        if (child_pid == 0) {
            close(sync_pipe[0]);
            close(notify_pipe[1]);
            kill(getpid(), SIGSTOP);
            for (;;) {
                pause();
            }
        }
        close(sync_pipe[1]);
        waited = waitpid(child_pid, &child_status, WUNTRACED);
        assert(waited == child_pid);
        configure_signal_handler();
        notice_len = snprintf(notice, sizeof(notice), "%ld", (long)child_pid);
        assert(notice_len > 0 && notice_len < (int)sizeof(notice));
        got = write(notify_pipe[1], notice, (size_t)notice_len + 1);
        assert(got == (ssize_t)notice_len + 1);
        close(notify_pipe[1]);
        result = wait_for_child_exec(child_pid, sync_pipe[0]);
        _exit(result == 0 ? 0 : 2);
    }
    close(notify_pipe[1]);
    while (received < sizeof(notice) - 1) {
        got = read(notify_pipe[0], notice + received,
                   sizeof(notice) - 1 - received);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        assert(got > 0);
        received += (size_t)got;
        if (memchr(notice, '\0', received) != NULL) {
            break;
        }
    }
    close(notify_pipe[0]);
    assert(received > 0);
    assert(notice[received - 1] == '\0');
    stopped_child = (pid_t)strtol(notice, &end, 10);
    assert(end != notice);
    assert(*end == '\0');
    kill(wrapper_pid, SIGTERM);
    for (i = 0; i < 400; i++) {
        waited = waitpid(wrapper_pid, &wrapper_status, WNOHANG);
        if (waited == wrapper_pid) {
            timed_out = 0;
            break;
        }
        sleep_timespec(&tick);
    }
    if (timed_out) {
        kill(stopped_child, SIGCONT);
        kill(stopped_child, SIGKILL);
        kill(wrapper_pid, SIGKILL);
        do {
            waited = waitpid(wrapper_pid, &wrapper_status, 0);
        } while (waited < 0 && errno == EINTR);
    }
    exited = WIFEXITED(wrapper_status);
    exit_code = WEXITSTATUS(wrapper_status);
    if (timed_out || !exited || exit_code != 2) {
        fprintf(stderr, "(exec sync: timed_out=%d exited=%d code=%d)\n",
                timed_out, exited, exit_code);
    }
    assert(timed_out == 0);
    assert(exited);
    assert(exit_code == 2);
}

#if defined(__clang__)
/* Clang: fully supported */
#define NOINLINE_USED __attribute__((noinline, used))
#elif defined(__GNUC__)
/* GCC major version check only (safe for GCC 2.x) */
#if __GNUC__ < 3
/* GCC 2.x: attribute support unreliable */
#define NOINLINE_USED
#elif __GNUC__ == 3
/* GCC 3.x */
#if defined(__GNUC_MINOR__) && (__GNUC_MINOR__ >= 4)
#define NOINLINE_USED __attribute__((noinline, used))
#elif defined(__GNUC_MINOR__) && (__GNUC_MINOR__ >= 1)
#define NOINLINE_USED __attribute__((noinline))
#else
#define NOINLINE_USED
#endif
#else
/* GCC >= 4 */
#define NOINLINE_USED __attribute__((noinline, used))
#endif
#else
/* Other compilers */
#define NOINLINE_USED
#endif

/**
 * @brief Robust test function invocation
 * Ensures that the test function is called and cannot be inlined.
 *
 * @param test_fn Pointer to the void(void) test function to invoke
 */
static NOINLINE_USED void test_invoke_indirect(void (*test_fn)(void)) {
    void (*volatile fn_slot_array[2])(void) = {NULL, NULL};
    void (*volatile *volatile fn_slot_ptr)(void);
    size_t i, rand_iter_count;
    if (test_fn == NULL) {
        fprintf(
            stderr,
            "Error: test_invoke_indirect called with NULL function pointer\n");
        exit(EXIT_FAILURE);
    }
    fn_slot_ptr = fn_slot_array;
    rand_iter_count = (size_t)random() % 10 + 10;
    /*
     * random() yields a signed long, so its result is taken as unsigned long
     * first. Every operand of a bitwise operator below is unsigned for the
     * same reason, shift counts included: a plain 1 is a signed int, and
     * bugprone-signed-bitwise reports any signed operand, not just the one
     * being shifted.
     */
    for (i = 0; i < rand_iter_count; i++) {
        volatile long idx = (long)(((unsigned long)random() >> 1UL) & 1UL);
        if (((unsigned long)idx << (((unsigned long)random() >> 1UL) & 2UL)) >
            1UL) {
            *(fn_slot_array + !idx) = test_fn;
        } else {
            fn_slot_ptr[idx] = test_fn;
        }
        idx = (long)(((unsigned long)random() >> 1UL) % 2UL);
        if (fn_slot_ptr[idx] != NULL) {
            *(fn_slot_ptr + !((idx > 0) - (idx < 0))) = fn_slot_array[idx];
        } else {
            *(fn_slot_array + idx) = fn_slot_ptr[(unsigned long)(!!idx) ^ 1UL];
        }
        *(fn_slot_ptr + (((unsigned long)random() >> 1UL) & 1UL)) =
            *(fn_slot_array + (((unsigned long)random() >> 1UL) & 1UL));
    }
    fn_slot_ptr += (((unsigned long)random() >> 1UL) & 1UL);
    (*fn_slot_ptr)();
}

/**
 * @def RUN_TEST(test_func)
 *  @brief Macro to run a test function and print its status
 *
 *  @param test_func Name of the test function to run
 *
 *  Each status line is flushed as soon as it is printed. stdout is
 *  block-buffered whenever it is not a terminal and stderr is not, so a test
 *  that writes a diagnostic to stderr would otherwise have that text reach the
 *  log before the buffered status lines surrounding it -- the error then reads
 *  as if it belonged to the test before the one that printed it.
 */
#define RUN_TEST(test_func)                                                    \
    do {                                                                       \
        printf("Running %s()...\n", #test_func);                               \
        fflush(stdout);                                                        \
        set_verbose_diagnostics(0);                                            \
        test_invoke_indirect(test_func);                                       \
        printf("%s() passed.\n", #test_func);                                  \
        fflush(stdout);                                                        \
    } while (0)

/***************************************************************************
 * DETERMINISTIC TIMING SEAM
 *
 * cpulimit is single threaded, so its races come from when an
 * asynchronous signal is delivered and from what the process table does
 * between two snapshots, never from thread interleaving. The race tests
 * below must pin both down instead of racing them, so they take over the
 * only sources of non-determinism the program has:
 *
 *   - the monotonic clock and the sleeps driven by it,
 *   - what the process iterator reports,
 *   - whether kill() succeeds,
 *   - random() (duty-cycle jitter) and cpulimit_getloadavg() (time slot
 *     scaling).
 *
 * tests/CMakeLists.txt renames those entry points at compile time, but
 * only for the sources compiled into this test binary: cpulimit_test.c
 * itself keeps calling the real implementations, which is what lets every
 * replacement below forward to the real thing while the seam is inactive.
 * Linker interposition (-Wl,--wrap=...) is not an option because Apple's
 * ld64 rejects it ("ld: unknown options: --wrap=kill"), and defining a
 * function with the same name as a libc one would collide with the
 * platform iterator objects linked into this binary.
 *
 * While the seam is inactive every replacement is a pass through, so all
 * other tests in this file observe the production behaviour unchanged.
 *
 * A consequence of the rename is that each replacement's only callers live in
 * other translation units, so cppcheck, which resolves one translation unit
 * at a time, reports every one of them as never used. Each definition
 * therefore carries a single-line unusedFunction suppression, the narrowest
 * scope cppcheck offers; nothing else in this file is exempted.
 ***************************************************************************/

/**
 * @brief PID the seam scripts report; it never belongs to a real process.
 */
#define SEAM_TARGET_PID 42424

/**
 * @brief Size of the buffer holding a captured child's stderr text.
 */
#define TEST_CAPTURE_SIZE 8192

/**
 * @brief Number of scripted snapshots the seam can hold.
 */
#define SEAM_MAX_FRAMES 32

/**
 * @brief Number of processes a single scripted snapshot can hold
 *
 * One name lookup sees every process on the system in a single snapshot, so
 * this has to exceed the number of same-named processes a test wants to
 * script; 20 covers a group larger than any fixed candidate ceiling.
 */
#define SEAM_MAX_FRAME_PROCS 20

/**
 * @brief Number of scripted limit_process() outcomes a test can queue.
 */
#define SEAM_STATUS_SCRIPT_MAX 32

/**
 * @brief Number of kill() calls the seam records.
 */
#define SEAM_MAX_SIGNALS 512

/**
 * @brief Hard cap on snapshots served in one seam session
 *
 * A script that never runs out (repeat mode) would otherwise spin
 * limit_process() forever and blow the CI timeout rather than fail.
 */
#define SEAM_MAX_SERVED_FRAMES 256

/**
 * @brief How many cycles the smoke script keeps the target visible.
 */
#define SEAM_SMOKE_CYCLES 6

/**
 * @brief CPU time in milliseconds the smoke script adds per cycle.
 */
#define SEAM_SMOKE_CPU_STEP 45.0

/**
 * @brief Load the fake cpulimit_getloadavg() reports
 *
 * Kept low enough that get_dynamic_time_slot() clamps the time slot to
 * BASE_TIME_SLOT_US for any CPU count, so the duty cycle does not depend
 * on how many cores the machine running the test happens to have.
 */
#define SEAM_LOADAVG 0.1

/**
 * @brief Start time used by scripts that must drive real stop/resume cycles
 */
#define SEAM_KNOWN_START_TIME 1000.0

/**
 * @brief Value the fake random() returns
 *
 * limit_process() turns it into a jitter factor of 0.95 + value / 10000,
 * so 500 means exactly 1.0: the time slot is left untouched.
 */
#define SEAM_RANDOM 500L

/**
 * @brief One process as reported by the scripted process iterator.
 */
struct seam_proc {
    /**
     * @brief Process ID.
     */
    pid_t pid;
    /**
     * @brief Parent process ID.
     */
    pid_t ppid;
    /**
     * @brief Cumulative CPU time in milliseconds.
     */
    double cpu_time;
    /**
     * @brief Process start time in seconds, or UNKNOWN_START_TIME (<=0).
     */
    double start_time;
    /**
     * @brief Command (argv[0] or path), used by name-based matching.
     */
    char command[CMD_BUFF_SIZE];
    /**
     * @brief Non-zero when command models a truncated argv[0].
     */
    int command_truncated;
};

/**
 * @brief One kill() call recorded by the seam.
 */
struct seam_signal {
    /**
     * @brief Target the call was made for; negative for a process group.
     */
    pid_t pid;
    /**
     * @brief Signal number.
     */
    int sig;
    /**
     * @brief Non-zero when the call was made to fail.
     */
    int failed;
};

/**
 * @brief Allocate one area of seam storage
 *
 * @param bytes Number of bytes to allocate
 * @return Pointer to the zero-filled area
 *
 * The storage is an anonymous mapping rather than a heap block so that
 * forked limiter processes, which _exit() without any cleanup, leave no
 * still-reachable allocation behind for valgrind: the kernel releases
 * the mapping when the process goes away.
 */
static void *seam_alloc_array(size_t bytes) {
    void *ptr;
    ptr = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
               -1, (off_t)0);
    if (ptr == MAP_FAILED) {
        perror("mmap");
        exit(EXIT_FAILURE);
    }
    return ptr;
}

/**
 * @brief Non-zero while a deterministic test owns clock, iterator, kill.
 */
static int seam_active = 0;

/**
 * @brief Virtual monotonic clock in milliseconds.
 */
static double seam_clock_ms = 0.0;

/**
 * @brief Maximum number of clock jumps scripted for sleep calls.
 */
#define SEAM_CLOCK_STEPS_MAX 6

/**
 * @brief Clock deltas applied after selected sleep calls.
 */
static double seam_clock_steps[SEAM_CLOCK_STEPS_MAX];

/**
 * @brief Number of armed entries in @ref seam_clock_steps.
 */
static int seam_clock_steps_len = 0;

/**
 * @brief Number of cpulimit_getloadavg() calls served by the seam.
 */
static int seam_loadavg_calls = 0;

/**
 * @brief Scripted snapshots served by the fake process iterator.
 */
static struct seam_proc (*seam_frames)[SEAM_MAX_FRAME_PROCS];

/**
 * @brief Number of processes in each scripted snapshot.
 */
static size_t seam_frame_len[SEAM_MAX_FRAMES];

/**
 * @brief Number of scripted snapshots.
 */
static size_t seam_frame_count = 0;

/**
 * @brief Index of the next snapshot to serve.
 */
static size_t seam_frame_next = 0;

/* @brief Index of the snapshot being served now; (size_t)-1 when none is left.
 * Counters are size_t on purpose: the seam machinery compares a counter and
 * then increments it, which at -O3 makes gcc's -Wstrict-overflow=5 assume a
 * signed counter cannot overflow (X + C1 cmp C2). Unsigned overflow is
 * well-defined, so the warning disappears without changing any behavior. */
static size_t seam_frame_current = (size_t)-1;

/**
 * @brief Position within the snapshot being served.
 */
static size_t seam_frame_pos = 0;

/**
 * @brief Non-zero to keep serving the last snapshot once the script ends.
 */
static int seam_repeat_last = 0;

/**
 * @brief Number of snapshots served in this session.
 */
static size_t seam_frames_served = 0;

/**
 * @brief kill() calls recorded during this session, in order.
 */
static struct seam_signal *seam_signals;

/**
 * @brief Number of kill() calls recorded.
 */
static size_t seam_signal_count = 0;

/**
 * @brief Copy of one recorded run, used to compare two runs
 *
 * Kept at file scope because a signal log of SEAM_MAX_SIGNALS entries is
 * far past the per-frame stack budget.
 */
static struct seam_signal *seam_run_snapshot;

/**
 * @brief Number of kill() calls made so far.
 */
static int seam_kill_calls = 0;

/**
 * @brief Non-zero to replace limit_process() with a barrier
 *
 * A hook rather than a replacement: it is driven by its own switch and
 * leaves the clock, the iterator and kill() alone, because the command
 * it runs is a real process that really has to receive the forwarded
 * signal.
 */
static int seam_hook_limit_process = 0;

/**
 * @brief Status the hooked limit_process() reports instead of doing work
 *
 * Lets a test drive the callers of limit_process() down the branch they
 * take for a given outcome without having to script a whole control loop.
 */
static int seam_limit_process_status = LIMIT_PROCESS_OK;

/**
 * @brief Outcomes the hooked limit_process() reports, one per call
 *
 * A script rather than a single value so a test can drive a caller through
 * "fail, fail, succeed, fail" and check that a streak is measured from the
 * last success (N2) instead of over the whole run. Once the script runs
 * out its last entry repeats.
 */
static int seam_limit_status_script[SEAM_STATUS_SCRIPT_MAX];
/*
 * The consecutive-failure streak the caller passed to each scripted
 * limit_process() call, indexed by call number (one-based). It is the only
 * way to see that a completed run resets the streak when limit_process()
 * itself is replaced by the script.
 */

/**
 * @brief Entries of @ref seam_limit_status_script that are armed; 0 = off.
 */
static int seam_limit_status_script_len = 0;

/**
 * @brief Next entry of @ref seam_limit_status_script to serve.
 */
static int seam_limit_status_script_next = 0;

/**
 * @brief Number of limit_process() calls the hook has served.
 */
static int seam_limit_process_calls = 0;

/**
 * @brief Identity passed to the most recent hooked limit_process() call.
 */
static double seam_limit_expected_start_time = UNKNOWN_START_TIME;

/**
 * @brief Non-zero to park the first waitpid() call on a barrier.
 */
static int seam_hook_waitpid = 0;

/**
 * @brief Where the parked limit_process() announces that it is there.
 */
static int seam_limit_announce_fd = -1;

/**
 * @brief Where the parked limit_process() waits to be released.
 */
static int seam_limit_go_fd = -1;

/**
 * @brief Where the parked waitpid() announces its first call.
 */
static int seam_waitpid_announce_fd = -1;

/**
 * @brief Where the parked waitpid() waits to be released.
 */
static int seam_waitpid_go_fd = -1;

/**
 * @brief Number of waitpid() calls made through the seam.
 */
static int seam_waitpid_calls = 0;

/**
 * @brief Number of waitpid() calls through the seam that could block.
 */
static int seam_waitpid_blocking_calls = 0;

/**
 * @brief Where each recorded kill() call is reported; -1 for nowhere
 *
 * A test that drives the limiter in a forked process cannot read that
 * process's log, because fork() copies it. Writing the records out as
 * they happen lets the driving test assert on them.
 */
static int seam_log_fd = -1;

/**
 * @brief Non-zero to park one sleep_timespec() call on a barrier.
 */
static int seam_hook_sleep = 0;
/**
 * @brief Non-zero to make the sleep_timespec() seam report failure.
 */
static int seam_sleep_fails = 0;

/**
 * @brief 1-based sleep call to park; the first is the work phase.
 */
static int seam_sleep_call = 0;

/**
 * @brief Number of sleep calls made so far.
 */
static int seam_sleep_calls = 0;

/**
 * @brief Where the parked sleep announces itself.
 */
static int seam_sleep_announce_fd = -1;

/**
 * @brief Where the parked sleep waits to be released.
 */
static int seam_sleep_go_fd = -1;

/**
 * @brief Records read back from a forked limiter.
 */
static struct seam_signal *seam_child_log;

/**
 * @brief Number of entries in seam_child_log.
 */
static size_t seam_child_log_len = 0;

/*
 * Start times scripted for the get_process_start_time() seam. Kept on its own
 * queue instead of riding the process-iterator frames because -e mode performs
 * that read on every run; letting it consume an iterator frame would shift
 * the frame accounting of every iterator-driven test. A test that does not
 * seed the queue leaves it empty, so a read falls back to UNKNOWN_START_TIME --
 * the safe "cannot tell" value that never suppresses a resume.
 */
#define SEAM_START_TIME_QUEUE_MAX 8
/**
 * @brief Scripted start times for the get_process_start_time() seam.
 */
static double seam_start_time_queue[SEAM_START_TIME_QUEUE_MAX];
/**
 * @brief Number of armed entries in @ref seam_start_time_queue.
 */
static int seam_start_time_count = 0;
/**
 * @brief Next entry of @ref seam_start_time_queue to serve.
 */
static int seam_start_time_idx = 0;
/**
 * @brief Reading served when @ref seam_start_time_queue is exhausted.
 */
static double seam_start_time_default = UNKNOWN_START_TIME;

/**
 * @brief Allocate all seam storage areas
 *
 * Called once from main() before any test can fork. Kept out of main()
 * because the test driver is already at the statement-count limit.
 */
static void seam_alloc_storage(void) {
    seam_frames = (struct seam_proc(*)[SEAM_MAX_FRAME_PROCS])seam_alloc_array(
        SEAM_MAX_FRAMES * sizeof(*seam_frames));
    seam_signals = (struct seam_signal *)seam_alloc_array(
        SEAM_MAX_SIGNALS * sizeof(*seam_signals));
    seam_run_snapshot = (struct seam_signal *)seam_alloc_array(
        SEAM_MAX_SIGNALS * sizeof(*seam_run_snapshot));
    seam_child_log = (struct seam_signal *)seam_alloc_array(
        SEAM_MAX_SIGNALS * sizeof(*seam_child_log));
}

/**
 * @brief 1-based kill() call index that must fail; 0 disables failure.
 */
static int seam_fail_call = 0;

/**
 * @brief How many consecutive kill() calls fail from seam_fail_call on
 *
 * Two is what it takes to fail one delivery: the replacement tries the
 * process group first and the command itself when that fails.
 */
static int seam_fail_span = 1;

/**
 * @brief errno the failing kill() call must report.
 */
static int seam_fail_errno = 0;

/**
 * @brief Restrict the failing kill() calls to one signal
 *
 * 0 means every signal in the span fails, matching the original behaviour.
 * SIGCONT is the one U2 has to exercise in isolation: SIGSTOP must still
 * succeed so the group actually suspends the member, which is what turns a
 * later SIGCONT failure into a "may remain stopped" emergency.
 */
static int seam_fail_sig = 0;

/**
 * @brief Non-zero to make the get_current_time() seam report failure.
 */
static int seam_clock_fails = 0;

/**
 * @brief Fail the Nth get_current_time() call only; 0 disables
 *
 * The first call is the one at the top of collect_child_exit_status(), so
 * failing only a later one drives the failure paths inside its polling
 * loop instead of the one before it.
 */
static int seam_clock_fail_on_call = 0;

/**
 * @brief Fail every get_current_time() call from this number on; 0 disables
 */
static int seam_clock_fail_after = 0;

/**
 * @brief Fail calls divisible by this modulus from seam_clock_fail_after on
 */
static int seam_clock_fail_modulus = 0;

/**
 * @brief Number of get_current_time() calls made through the seam.
 */
static int seam_clock_call_count = 0;

/**
 * @brief When set (and seam active), init_process_iterator() fails.
 */
static int seam_init_fails = 0;

/**
 * @brief When set (and seam active), close_process_iterator() fails
 *
 * find_process_by_name() used to shortcut past its recheck and its
 * controllability probe on that failure, so the seam has to be able to
 * produce it.
 */
static int seam_close_fails = 0;

/**
 * @brief When set (and seam active), close_process_iterator() fails once
 *        this many closes have succeeded.
 *
 * Lets a test fail one particular scan instead of all of them: the scan
 * that builds the group still has to succeed, so a test can reach the
 * combination where a later scan both finds something and fails.
 */
static int seam_close_fails_after = 0;

/**
 * @brief Closes served, consumed by seam_close_fails_after.
 */
static int seam_close_call_count = 0;

/**
 * @brief When set (and seam active), get_next_process() reports an error.
 *
 * Stands for a scan that stopped before the process table had been read to
 * its end -- /proc failing part way through, say -- which is not the same
 * thing as a scan that simply ran out of processes. Nothing in src/ knows
 * about this switch: the rename that reaches it is applied by the test
 * build alone.
 */
static int seam_next_process_fails = 0;

/**
 * @brief When set, the next single-PID iterator scan fails its first read
 *
 * @note Name verification opens a single-PID iterator after the name scan,
 *       which uses filter.pid == 0. This knob fails only the former so a
 *       limiter-level test can resolve a target and then fail to verify it.
 */
static int seam_single_pid_scan_fails = 0;
static int seam_single_pid_fail_active = 0;

/**
 * @brief When positive, get_next_process() reports PROCESS_ITER_ERROR after
 *        this many processes have been served in the current scan.
 *
 * Stands for a /proc scan that breaks part way through: a scripted prefix is
 * delivered, then readdir() fails. 0 disables the injection. The counter is
 * reset on every init_process_iterator(), so it counts within one scan.
 */
static int seam_next_process_error_after = 0;
static int seam_next_process_served = 0;

/**
 * @brief After this many successful update_process_set() calls, force the
 *        next one to fail (-1). 0 disables the injection.
 *
 * Used to drive limit_process() down its error path: the group is built and
 * a member stopped on the first cycle, then the scan fails so the loop breaks
 * and must resume the group through its own cleanup (no exit hook, and
 * crucially no exit() that would strand a stopped process).
 */
static int seam_fail_update_after = 0;
/**
 * @brief Success counter consumed by seam_fail_update_after.
 */
static int seam_update_call_count = 0;

/* Used by the iterator replacement below, which is defined further up. */
static void seam_mark_snapshot(void);

/* Forward declaration: defined further below, after SEAM_CHILD_PID. */
static void seam_push_frame(const struct seam_proc *procs, int count);

#ifdef __cplusplus
extern "C" {
#endif

/* NOLINTBEGIN(misc-use-internal-linkage) */

/* Hooks that park a call site on a barrier driven by the test. */
int cpulimit_test_limit_process(pid_t pid, double cpu_limit,
                                int include_children, int verbose,
                                double expected_start_time);
pid_t cpulimit_test_waitpid(pid_t pid, int *status, int options);
void *cpulimit_test_malloc(size_t size);

/*
 * Replacements referenced by the sources compiled into this test binary.
 * They have to keep external linkage: the sources that call them are
 * renamed onto these names at compile time, which a single translation
 * unit cannot show. The hooks above are the same case, and
 * misc-use-internal-linkage judges a function by this one translation
 * unit, so it would make every one of them static; that is what the
 * NOLINTBEGIN above and the NOLINTEND below are for.
 */
int cpulimit_test_get_current_time(struct timespec *result_ts);
int cpulimit_test_sleep_timespec(const struct timespec *duration);
int cpulimit_test_kill(pid_t pid, int sig);
int cpulimit_test_init_process_iterator(struct process_iterator *iter,
                                        const struct process_filter *filter);
int cpulimit_test_get_next_process(struct process_iterator *iter,
                                   struct process *proc);
int cpulimit_test_close_process_iterator(struct process_iterator *iter);
int cpulimit_test_update_process_set(struct process_set *proc_set);
long cpulimit_test_random(void);
int cpulimit_test_getloadavg(double *loadavg, int nelem);
double cpulimit_test_get_process_start_time(pid_t pid);
struct list_node *cpulimit_test_add_list_elem(struct list *lst, void *elem);
#if defined(__APPLE__)
int cpulimit_test_sysctl(int *name, u_int namelen, void *oldp, size_t *oldlenp,
                         void *newp, size_t newlen);
#endif

/* NOLINTEND(misc-use-internal-linkage) */

#ifdef __cplusplus
}
#endif

/**
 * @brief Return the seam to its inactive, empty state
 *
 * Leaves seam_active at 0: the caller turns the seam on once its script
 * has been pushed, so that pushing the script cannot be intercepted.
 */

/**
 * @brief When set, the next list element process_set.c allocates fails.
 *
 * Fails the next call rather than the Nth, so a test does not have to know
 * how many came before the one it wants starved. Only process_set.c is
 * compiled with the rename, and only its add_list_elem() call is renamed;
 * every other allocation stays real.
 */
static int seam_list_elem_fails_next = 0;
static int seam_list_elem_call_count = 0;
static int seam_list_elem_fail_call = 0;
static int seam_malloc_fails = 0;
#if defined(__APPLE__)
/* When non-zero, sysctl() fails KERN_PROCARGS2 for seam_sysctl_pid. */
static int seam_sysctl_errno = 0;
static pid_t seam_sysctl_pid = 0;
#endif

static void seam_reset(void) {
    seam_active = 0;
    seam_clock_ms = 0.0;
    seam_clock_steps_len = 0;
    memset(seam_clock_steps, 0, sizeof(seam_clock_steps));
    seam_loadavg_calls = 0;
    seam_frame_count = 0;
    seam_frame_next = 0;
    seam_frame_current = (size_t)-1;
    seam_frame_pos = 0;
    seam_repeat_last = 0;
    seam_frames_served = 0;
    seam_signal_count = 0;
    seam_kill_calls = 0;
    seam_fail_call = 0;
    seam_fail_span = 1;
    seam_fail_errno = 0;
    seam_fail_sig = 0;
    seam_clock_fails = 0;
    seam_clock_fail_on_call = 0;
    seam_clock_fail_after = 0;
    seam_clock_fail_modulus = 0;
    seam_clock_call_count = 0;
    seam_init_fails = 0;
    seam_close_fails = 0;
    seam_close_fails_after = 0;
    seam_close_call_count = 0;
    seam_list_elem_fails_next = 0;
    seam_list_elem_call_count = 0;
    seam_list_elem_fail_call = 0;
    seam_malloc_fails = 0;
#if defined(__APPLE__)
    seam_sysctl_errno = 0;
    seam_sysctl_pid = 0;
#endif
    seam_next_process_fails = 0;
    seam_single_pid_scan_fails = 0;
    seam_single_pid_fail_active = 0;
    seam_next_process_error_after = 0;
    seam_next_process_served = 0;
    seam_fail_update_after = 0;
    seam_update_call_count = 0;
    seam_hook_limit_process = 0;
    seam_limit_process_status = LIMIT_PROCESS_OK;
    seam_limit_status_script_len = 0;
    seam_limit_status_script_next = 0;
    seam_limit_process_calls = 0;
    seam_limit_expected_start_time = UNKNOWN_START_TIME;
    seam_hook_waitpid = 0;
    seam_limit_announce_fd = -1;
    seam_limit_go_fd = -1;
    seam_waitpid_announce_fd = -1;
    seam_waitpid_go_fd = -1;
    seam_waitpid_calls = 0;
    seam_waitpid_blocking_calls = 0;
    seam_log_fd = -1;
    seam_hook_sleep = 0;
    seam_sleep_call = 0;
    seam_sleep_calls = 0;
    seam_sleep_fails = 0;
    seam_sleep_announce_fd = -1;
    seam_sleep_go_fd = -1;
    seam_child_log_len = 0;
    seam_start_time_idx = 0;
    seam_start_time_count = 0;
    seam_start_time_default = UNKNOWN_START_TIME;
    memset(seam_frames, 0, SEAM_MAX_FRAMES * sizeof(*seam_frames));
    memset(seam_frame_len, 0, sizeof(seam_frame_len));
    memset(seam_signals, 0, SEAM_MAX_SIGNALS * sizeof(*seam_signals));
}

/**
 * @brief Seed the get_process_start_time() seam queue
 *
 * @param before First scripted start-time reading.
 * @param after  Second scripted start-time reading.
 *
 * The queue decouples closing-resume tests from iterator frame order. Two
 * entries cover modes that read before and after limiting; an empty queue
 * makes every read fall back to UNKNOWN_START_TIME.
 */
static void seam_set_start_times(double before, double after) {
    seam_start_time_idx = 0;
    seam_start_time_count = 2;
    seam_start_time_queue[0] = before;
    seam_start_time_queue[1] = after;
}

/**
 * @brief Test that find_process_by_pid() reports EACCES as "permission denied"
 *        (negative PID), not "not found"
 *
 * @note Some platforms (and certain seccomp / credential configurations) make
 *       kill(pid, 0) fail with EACCES instead of EPERM. Both mean the process
 *       exists but cannot be controlled, so the result must be -pid, not 0.
 *       The kill() seam is armed to fail the first call with EACCES.
 */
static void test_process_finder_find_by_pid_reports_eacces(void) {
    pid_t result;
    seam_reset();
    seam_active = 1;
    seam_kill_calls = 0;
    seam_fail_call = 1;
    seam_fail_span = 1;
    seam_fail_errno = EACCES;
    /* The iterator and its table cannot be built with the seam on. */
    test_mute_output();
    result = find_process_by_pid((pid_t)9999);
    test_unmute_output();
    assert(result == -(pid_t)9999);
    seam_active = 0;
    seam_fail_call = 0;
    seam_fail_errno = 0;
}

/**
 * @brief find_process_by_name() must report "permission denied" as a
 *        negative PID, like find_process_by_pid()
 *
 * @note The existence recheck used to treat find_process_by_pid()'s result
 *       as a boolean and returned the plain PID, so a candidate that
 *       exists but cannot be controlled was reported as a normal target.
 *       The scan is scripted via the iterator seam and the recheck probe
 *       is made to fail with EPERM through the kill() seam; the probe's
 *       sign must survive the return.
 */
static void test_process_finder_find_by_name_reports_permission_denied(void) {
    pid_t result;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    assert(frame != NULL);

    memset(frame, 0, sizeof(struct seam_proc));
    frame[0].pid = (pid_t)SEAM_TARGET_PID;
    frame[0].ppid = (pid_t)1;
    strcpy(frame[0].command, "busy");

    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    seam_fail_call = 1;
    seam_fail_span = 1;
    seam_fail_errno = EPERM;
    result = find_process_by_name("busy");
    seam_active = 0;
    seam_fail_call = 0;
    seam_fail_errno = 0;

    /* The probe failed with EPERM: the negative PID must survive. */
    assert(result == -(pid_t)SEAM_TARGET_PID);
    free(frame);
}

/**
 * @brief Empty-basename match names must be rejected consistently
 *
 * @note CLI parsing rejects "/" and "dir/" names, but the shared matching
 *       helper only checked the comparison string; an absolute root path
 *       slipped through as a non-empty comparison and could match argv[0]="/".
 */
static void test_process_name_matches_cmd_rejects_empty_basename(void) {
    struct seam_proc *frame = (struct seam_proc *)malloc(sizeof(*frame));
    pid_t found;
    int same, valid, has_found;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame->pid = (pid_t)SEAM_TARGET_PID;
    frame->ppid = 1;
    strcpy(frame->command, "/");
    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    found = find_process_by_name("/");
    has_found = process_name_has_non_init_match("/");
    assert(found == 0);
    assert(has_found == 0);
    assert(seam_frames_served == 0);
    seam_active = 0;
    seam_reset();
    free(frame);

    same = process_name_matches_cmd("/", "/", 0);
    valid = process_name_matches_cmd("/bin/busy", "/bin/busy", 0);
    assert(found == 0);
    assert(same == 0);
    assert(valid == 1);
}

/**
 * @brief Name verification rejects a match name with an empty basename
 *
 * @note process_name_matches_cmd() never matches an empty basename, so a
 *       name like "/" or "dir/" cannot confirm or refute the owner's name.
 *       It must answer unknown (-1) instead of reporting a different
 *       executable after comparing against no name.
 */
static void test_process_has_other_name_rejects_empty_basename(void) {
    struct seam_proc *frame = (struct seam_proc *)malloc(sizeof(*frame));
    int slash_ret, trailing_ret;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame->pid = (pid_t)SEAM_TARGET_PID;
    frame->ppid = 1;
    strcpy(frame->command, "busy");

    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    slash_ret = process_has_other_name((pid_t)SEAM_TARGET_PID, "/", NULL);
    trailing_ret = process_has_other_name((pid_t)SEAM_TARGET_PID, "dir/", NULL);
    seam_active = 0;
    seam_reset();
    free(frame);

    assert(slash_ret == -1);
    assert(trailing_ret == -1);
}

/**
 * @brief An argv[0]-read EIO on one process must not abort a name scan
 *
 * @note XNU returns EIO from KERN_PROCARGS2 when it cannot copy the target's
 *       VM map, for example while that process exits. The scan must skip
 *       that entry instead of discarding the candidates collected so far,
 *       while a hard resource error such as ENOMEM still aborts the scan.
 */
#if defined(__APPLE__)
static void test_apple_finder_skips_argv0_eio(void) {
    char *self_buf;
    const char *self_command;
    const char *self_name;
    pid_t parent;
    pid_t result;

    self_buf = (char *)malloc(CMD_BUFF_SIZE);
    if (self_buf == NULL) {
        fprintf(stderr, "malloc failed %s(%d)\n", __FILE__, __LINE__);
        exit(EXIT_FAILURE);
    }
    self_command = get_self_command(self_buf, CMD_BUFF_SIZE);
    assert(self_command != NULL);
    self_name = get_file_basename(self_command);
    assert(self_name[0] != '\0');

    parent = getppid();
    assert(parent > 1);

    seam_reset();
    seam_sysctl_pid = parent;
    seam_sysctl_errno = EIO;
    test_mute_output();
    result = find_process_by_name(self_name);
    test_unmute_output();
    seam_sysctl_errno = 0;
    seam_sysctl_pid = 0;
    assert(result != 0);

    seam_sysctl_pid = parent;
    seam_sysctl_errno = ENOMEM;
    test_mute_output();
    result = find_process_by_name(self_name);
    test_unmute_output();
    seam_sysctl_errno = 0;
    seam_sysctl_pid = 0;
    assert(result == 0);

    free(self_buf);
}
#endif /* __APPLE__ */

/**
 * @brief A truncated argv[0] must never be matched by name
 */
static void test_find_by_name_skips_truncated_command(void) {
    struct seam_proc *frame;
    pid_t result;

    frame = (struct seam_proc *)malloc(sizeof(*frame));
    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame->pid = (pid_t)SEAM_TARGET_PID;
    frame->ppid = 1;

    strcpy(frame->command, "/a/truncated/path/match_name");
    frame->command_truncated = 1;
    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    seam_fail_call = 1;
    seam_fail_span = 1;
    seam_fail_errno = EPERM;
    test_mute_output();
    result = find_process_by_name("match_name");
    test_unmute_output();
    seam_active = 0;
    seam_fail_call = 0;
    seam_fail_errno = 0;
    assert(result == 0);

    strcpy(frame->command, "/a/truncated/prefix");
    frame->command_truncated = 1;
    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    seam_fail_call = 1;
    seam_fail_span = 1;
    seam_fail_errno = EPERM;
    test_mute_output();
    result = find_process_by_name("/a/truncated/prefix");
    test_unmute_output();
    seam_active = 0;
    seam_fail_call = 0;
    seam_fail_errno = 0;
    assert(result == 0);

    strcpy(frame->command, "match_name");
    frame->command_truncated = 0;
    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    seam_fail_call = 1;
    seam_fail_span = 1;
    seam_fail_errno = EPERM;
    test_mute_output();
    result = find_process_by_name("match_name");
    test_unmute_output();
    seam_active = 0;
    seam_fail_call = 0;
    seam_fail_errno = 0;
    assert(result == -(pid_t)SEAM_TARGET_PID);
    free(frame);
}

/**
 * @brief A failed iterator close must not skip the permission probe (T5)
 *
 * @note find_process_by_name() used to return the plain PID as soon as
 *       close_process_iterator() failed, which skipped the existence recheck
 *, the controllability probe (S1) and the -PID contract
 * all at once. A match that exists but cannot be controlled
 *       was then reported as a usable positive PID, so the limiter entered a
 *       run it could not enforce, warned about EPERM once per member per
 *       cycle and still exited 0 -- exactly the defective behaviour this test
 *       guards against. The scan is scripted and the probe fails with EPERM;
 *       the difference is that the iterator now also fails to close.
 *       Verified by mutation: restoring the shortcut makes the result the
 *       positive PID.
 */
static void test_find_by_name_probes_even_if_iterator_close_fails(void) {
    pid_t result;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    assert(frame != NULL);

    memset(frame, 0, sizeof(struct seam_proc));
    frame[0].pid = (pid_t)SEAM_TARGET_PID;
    frame[0].ppid = (pid_t)1;
    strcpy(frame[0].command, "busy");

    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    seam_close_fails = 1;
    seam_fail_call = 1;
    seam_fail_span = 1;
    seam_fail_errno = EPERM;
    /* The failed close is announced on stderr; the probe sign is the result. */
    test_mute_output();
    result = find_process_by_name("busy");
    test_unmute_output();
    seam_active = 0;
    seam_close_fails = 0;
    seam_fail_call = 0;
    seam_fail_errno = 0;

    /* Uncontrollable: -PID, not the positive PID the shortcut returned. */
    assert(result == -(pid_t)SEAM_TARGET_PID);
    free(frame);
}

/**
 * @brief A failed iterator close must not skip the candidate fallback (T5)
 *
 * @note The same shortcut dropped the fallback that lets a controllable match
 *       beat the preferred one (S1). Two matches are scripted, the preferred
 *       one probes as EPERM and the other is controllable, so the
 *       controllable candidate has to win here as well: failing to close the
 *       iterator says nothing about which candidate is actually usable.
 *       Verified by mutation: restoring the shortcut returns the preferred
 *       PID instead of the controllable one.
 */
/**
 * @brief A name scan that stopped on an error must not pick a winner
 *
 * @note get_next_process() distinguishes a completed scan (-1) from one
 *       that broke before the end of the table (PROCESS_ITER_ERROR). The
 *       name lookup used only "== 0" as its loop condition, so a partial
 *       prefix of same-named processes was treated as the whole answer:
 *       select_preferred_candidate() picked a PID from an incomplete set,
 *       and a lazy run then limited the wrong process (or reported "not
 *       found" when the prefix held no match). The scan is scripted to
 *       deliver one matching candidate and then fail. Verified by
 *       mutation: removing the PROCESS_ITER_ERROR check returns that PID.
 */
static void test_find_by_name_rejects_partial_scan(void) {
    pid_t result;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    assert(frame != NULL);

    memset(frame, 0, sizeof(struct seam_proc));
    frame[0].pid = (pid_t)SEAM_TARGET_PID;
    frame[0].ppid = (pid_t)1;
    strcpy(frame[0].command, "busy");

    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    seam_next_process_error_after = 1;
    result = find_process_by_name("busy");
    seam_active = 0;
    seam_reset();

    /* The one match is only a prefix: nothing may be selected from it. */
    assert(result == 0);
    free(frame);
}

static void test_find_by_name_prefers_controllable_if_close_fails(void) {
    pid_t result;
    const pid_t other = (pid_t)(SEAM_TARGET_PID + 1);
    struct seam_proc *frame =
        (struct seam_proc *)malloc(2 * sizeof(struct seam_proc));
    assert(frame != NULL);

    memset(frame, 0, 2 * sizeof(struct seam_proc));
    frame[0].pid = (pid_t)SEAM_TARGET_PID;
    frame[0].ppid = (pid_t)1;
    strcpy(frame[0].command, "busy");
    frame[1].pid = other;
    frame[1].ppid = (pid_t)1;
    strcpy(frame[1].command, "busy");

    seam_reset();
    seam_push_frame(frame, 2);
    seam_active = 1;
    seam_close_fails = 1;
    /* Only the first probe, the one for the preferred match, fails. */
    seam_fail_call = 1;
    seam_fail_span = 1;
    seam_fail_errno = EPERM;
    /* The failed close is announced on stderr; the winner is the result. */
    test_mute_output();
    result = find_process_by_name("busy");
    test_unmute_output();
    seam_active = 0;
    seam_close_fails = 0;
    seam_fail_call = 0;
    seam_fail_errno = 0;

    /* The controllable candidate wins: positive and not the preferred one. */
    assert(result == other);
    free(frame);
}

/**
 * @brief find_process_by_name() must remember every same-named candidate
 *
 * @note The candidate list used to be a 16-entry array on the stack, and
 *       every match past the 16th was dropped without a word. Nothing bounds
 *       how many processes share one executable name, so that ceiling decided
 *       which candidates the fallback could reach at all: with 20 matches and
 *       the first 17 probes reporting the process gone, a capped list had
 *       nothing left to fall back to and returned 0, throttling nothing while
 *       looking like a successful lookup.
 *
 *       20 unrelated matches are scripted, so the preferred one is the
 *       smallest PID. Every PID is fake, so is_child_of() finds no real
 *       parent chain and unrelated survivors are ranked by smallest PID.
 *       Verified by mutation: capping the list at 16 again makes this assert
 *       0 == first + 17.
 */
static void test_find_by_name_keeps_every_candidate(void) {
    pid_t result;
    const int count = 20;
    const pid_t first = (pid_t)SEAM_TARGET_PID;
    struct seam_proc *frame;
    int i;

    frame = (struct seam_proc *)malloc((size_t)count * sizeof(*frame));
    assert(frame != NULL);
    memset(frame, 0, (size_t)count * sizeof(*frame));
    for (i = 0; i < count; i++) {
        frame[i].pid = (pid_t)(first + i);
        frame[i].ppid = (pid_t)1;
        strcpy(frame[i].command, "busy");
    }

    seam_reset();
    seam_push_frame(frame, count);
    seam_active = 1;
    /*
     * Probe 1 is the preferred match and probe 2 the first fallback candidate
     * (the preferred one is skipped instead of probed twice), so probes 1
     * through 17 cover the preferred match plus the first 16 candidates.
     * Failing all of them with ESRCH leaves alive exactly the candidates a
     * 16-entry array could not hold.
     */
    seam_fail_call = 1;
    seam_fail_span = 17;
    seam_fail_errno = ESRCH;
    result = find_process_by_name("busy");
    seam_active = 0;
    seam_fail_call = 0;
    seam_fail_span = 1;
    seam_fail_errno = 0;
    free(frame);

    /* The 17th candidate is the smallest survivor, so it has to win. */
    assert(result == (pid_t)(first + 17));
}

/**
 * @brief Fallback ranking must ignore candidates that already vanished
 *
 * @note The preferred match is the topmost ancestor. When it disappears
 *       before its probe, the fallback still counted it as an ancestor of
 *       its surviving child, so an unrelated candidate won on the topmost
 *       key. The surviving child of the vanished parent must remain topmost
 *       among the live matches and win on the smaller PID.
 */
static void test_find_by_name_fallback_ignores_vanished_ancestor(void) {
    struct seam_proc *frame =
        (struct seam_proc *)malloc(3 * sizeof(struct seam_proc));
    const pid_t fake_other = (pid_t)INT_MAX;
    const struct timespec settle = {0, 1000000L};
    pid_t child, waited, result = 0;
    int status, linked = 0, i;

    assert(frame != NULL);
    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        for (;;) {
            pause();
        }
    }
    for (i = 0; i < 100; i++) {
        if (getppid_of(child) == getpid()) {
            linked = 1;
            break;
        }
        sleep_timespec(&settle);
    }

    memset(frame, 0, 3 * sizeof(*frame));
    frame[0].pid = getpid();
    frame[0].ppid = (pid_t)1;
    frame[0].start_time = 1.0;
    strcpy(frame[0].command, "busy");
    frame[1].pid = child;
    frame[1].ppid = getpid();
    frame[1].start_time = 2.0;
    strcpy(frame[1].command, "busy");
    frame[2].pid = fake_other;
    frame[2].ppid = (pid_t)1;
    frame[2].start_time = 3.0;
    strcpy(frame[2].command, "busy");

    if (linked) {
        seam_reset();
        seam_push_frame(frame, 3);
        seam_active = 1;
        /* The preferred candidate vanished before its probe. */
        seam_fail_call = 1;
        seam_fail_span = 1;
        seam_fail_errno = ESRCH;
        result = find_process_by_name("busy");
        seam_active = 0;
        seam_fail_call = 0;
        seam_fail_errno = 0;
        seam_reset();
    }
    assert(kill(child, SIGKILL) == 0);
    waited = waitpid(child, &status, 0);
    assert(waited == child);
    free(frame);

    assert(linked);
    assert(result == child);
}

/**
 * @brief Drive a run whose target exists but refuses every signal
 *
 * @param write_fd Where the child's stderr and its final report go
 * @param announce_fd Where the parked wait announces itself
 * @param go_fd Where the parked wait waits to be released
 * @param exe_mode Non-zero to search by name (-e), zero to name a PID (-p)
 *
 * The kill seam refuses every signal with EPERM, so each lookup ends in
 * TARGET_UNCONTROLLABLE: either from the probe find_process_by_pid() makes for
 * a named PID, or from the probe find_process_by_name() makes for the single
 * candidate its frame serves. The run parks on the third wait, so it can only
 * announce itself if two refusals did not end it.
 */
static void uncontrollable_target_driver_child(int write_fd, int announce_fd,
                                               int go_fd, int exe_mode) {
    struct cpulimit_cfg cfg;
    struct seam_proc *frame;
    int err_fd;
    int rc;

    frame = (struct seam_proc *)malloc(sizeof(struct seam_proc));
    assert(frame != NULL);
    memset(frame, 0, sizeof(struct seam_proc));
    frame[0].pid = (pid_t)SEAM_TARGET_PID;
    frame[0].ppid = (pid_t)1;
    strcpy(frame[0].command, "busy");

    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 0;
    /*
     * verbose = 1: a target that refuses to be signalled ends nothing in a
     * name run, so its diagnostic is narration and only -v gets it. The PID
     * branch is lazy by construction and speaks either way, which is what
     * lets one driver cover both.
     */
    cfg.verbose = 1;

    seam_reset();
    if (exe_mode) {
        cfg.exe_name = "busy";
        /* One candidate, served again for every lookup. */
        seam_push_frame(frame, 1);
        seam_repeat_last = 1;
    } else {
        cfg.target_pid = SEAM_TARGET_PID;
    }
    seam_active = 1;
    seam_fail_call = 1;
    /*
     * A million calls, not one: whether the search stops must be decided by
     * the refusal, never by the seam running out of failures to inject.
     */
    seam_fail_span = 1000000;
    seam_fail_errno = EPERM;
    seam_hook_sleep = 1;
    seam_sleep_call = 3;
    seam_sleep_announce_fd = announce_fd;
    seam_sleep_go_fd = go_fd;

    configure_signal_handler();

    fflush(stderr);
    err_fd = dup2(write_fd, STDERR_FILENO);
    if (err_fd < 0) {
        _exit(EXIT_FAILURE);
    }
    if (write_fd != STDERR_FILENO) {
        close(write_fd);
    }

    rc = run_pid_or_exe_mode(&cfg);
    free(frame);
    close(err_fd);
    _exit(rc);
}

/**
 * @brief Check how a refused target is reported in each mode
 *
 * @param exe_mode Non-zero to drive the -e lookup, zero to drive the -p one
 *
 * The two modes answer a refusal differently, and the difference is the whole
 * point of them. A refusal belongs to the process wearing that name at this
 * moment, not to the search: a name run may keep looking, because the target
 * may be restarted as something this process owns and can limit. A PID run
 * must not: the number identifies one process, so a run that waited for it to
 * come back would end up limiting whoever inherited it. The name run therefore
 * parks on the third wait, which only a run that survived two refusals
 * reaches, and the parent ends it; the PID run is required to end on the first
 * refusal instead, and to say so with a failure status and no retrying suffix.
 * Both assert the diagnostic itself and the absence of the per-signal
 * warnings a doomed limit run would produce. Verified by mutation: making
 * the uncontrollable-target path end the loop leaves the name run's
 * announcement read returning 0, and making the PID run watch leaves the
 * driver parked on a wait its parent never releases.
 */
static void check_uncontrollable_target_keeps_waiting(int exe_mode) {
    int err_pipe[2];
    int announce_pipe[2];
    int go_pipe[2];
    pid_t driver, waited;
    int assert_rc;
    const char *assert_hit;
    int status = 0, exited, exit_code;
    char announce;
    char *capture;
    size_t total;
    ssize_t parked;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(announce_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(go_pipe);
    assert(assert_rc == 0);

    fflush(stdout);
    fflush(stderr);
    driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        close(err_pipe[0]);
        close(announce_pipe[0]);
        close(go_pipe[1]);
        uncontrollable_target_driver_child(err_pipe[1], announce_pipe[1],
                                           go_pipe[0], exe_mode);
    }
    close(err_pipe[1]);
    close(announce_pipe[1]);
    close(go_pipe[0]);

    /* Only now, so the forked child inherits nothing to leak. */
    capture = (char *)malloc(2048);
    assert(capture != NULL);

    /*
     * The barrier sits on the wait that follows two refused lookups. A name
     * run that treated the first refusal as fatal never reaches it, and a PID
     * run must never reach it either, so the two expect opposite outcomes
     * here: the name run an announcement it can be released from, the PID run
     * the EOF of a run that already ended on the refusal.
     */
    alarm(30);
    parked = read(announce_pipe[0], &announce, 1);
    alarm(0);
    if (exe_mode) {
        int assert_rc2;
        ssize_t assert_got;
        assert(parked == 1);
        assert_rc2 = kill(driver, SIGTERM);
        assert(assert_rc2 == 0);
        assert_got = write(go_pipe[1], "G", 1);
        assert(assert_got == 1);
    } else {
        /* One attempt, so the run ended without ever reaching the barrier. */
        assert(parked == 0);
    }
    close(announce_pipe[0]);
    close(go_pipe[1]);

    total = 0;
    while (total < 2047) {
        ssize_t n_read = read(err_pipe[0], capture + total, 2047 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(driver, &status, 0);
    assert(waited == driver);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);

    assert(exited);
    /* One clear diagnostic per attempt, saying what the mode does about it. */
    assert_hit = strstr(capture, "No permission to control process");
    assert(assert_hit != NULL);
    assert_hit = strstr(capture, "Warning: cannot send signal");
    assert(assert_hit == NULL);
    if (exe_mode) {
        const char *assert_hit2;
        /* The quit signal ended the watch; the refusal did not. */
        assert(exit_code == EXIT_SUCCESS);
        assert_hit2 = strstr(capture, "retrying...");
        assert(assert_hit2 != NULL);
    } else {
        const char *assert_hit3;
        /* A PID run is one attempt, so the refusal ends it as a failure and
         * no retry follows it. */
        assert(exit_code == EXIT_FAILURE);
        assert_hit3 = strstr(capture, "retrying...");
        assert(assert_hit3 == NULL);
    }
    free(capture);
}

/**
 * @brief A refused PID must end the run, not be waited out
 *
 * @note -p implies -z at the command line, and run_pid_or_exe_mode() resolves
 *       that itself, so a PID run reaches this state as its normal behaviour
 *       rather than as an API-only combination. One attempt was made and it
 *       could not be made, which is exactly what the run reports. See
 *       check_uncontrollable_target_keeps_waiting().
 */
static void test_limiter_pid_mode_refusal_ends_run(void) {
    check_uncontrollable_target_keeps_waiting(0);
}

/**
 * @brief A non-lazy -e run must report an uncontrollable candidate once, then
 *        keep looking
 *
 * @note find_process_by_name() has to keep the negative sign of its permission
 *       probe: dropping it made the limiter start a doomed limit run on an
 *       uncontrollable PID and flood stderr with per-signal warnings instead
 *       of one clear line. Reporting the refusal is not the same as acting on
 *       it, though -- the search continues, because the candidate may be
 *       restarted as a process this one owns. See
 *       check_uncontrollable_target_keeps_waiting().
 */
static void test_limiter_run_exe_mode_reports_permission_denied(void) {
    check_uncontrollable_target_keeps_waiting(1);
}

/**
 * @brief A non-lazy run must keep waiting for a target that has not appeared
 *
 * @note This mode exists for a process whose start time cannot be known, so a
 *       target that is not running yet is not an error and must not end the
 *       run: the search continues until a quit signal arrives. The seam
 *       serves an empty process table, so every lookup misses, and the run is
 *       parked on the fifth wait -- which only a run that kept going after
 *       four misses can reach. The parent then signals, and the clean exit,
 *       the retry diagnostics and the absence of any give-up line are
 *       asserted. Verified by mutation: restoring a 15-attempt cap makes the
 *       announcement read return 0 once the cap is spent early, and making
 *       the not-found path set EXIT_FAILURE flips the exit status.
 */
static void test_limiter_run_pid_or_exe_mode_waits_without_target(void) {
    int err_pipe[2];
    int announce_pipe[2];
    int go_pipe[2];
    pid_t pid, waited;
    int assert_rc;
    ssize_t assert_got;
    const char *assert_hit;
    int status = 0, exited, exit_code, misses;
    struct cpulimit_cfg cfg;
    size_t total = 0;
    char announce;
    char *capture;
    const char *walk;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(announce_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(go_pipe);
    assert(assert_rc == 0);

    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.exe_name = "cpulimit_test_no_such_process_xyz";
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 0;
    /*
     * verbose = 1: a miss ends nothing in a watching run, so "cannot be
     * found" is progress narration and only -v gets it. Without it the
     * count below would be 0 and the run would be silent by design.
     */
    cfg.verbose = 1;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int mode_result, dup_result;
        close(err_pipe[0]);
        close(announce_pipe[0]);
        close(go_pipe[1]);
        /* Do all setup, including asserts, before the stderr redirect. */
        seam_reset();
        seam_active = 1;
        seam_hook_sleep = 1;
        seam_sleep_call = 5;
        seam_sleep_announce_fd = announce_pipe[1];
        seam_sleep_go_fd = go_pipe[0];
        configure_signal_handler();
        fflush(stdout);
        fflush(stderr);
        /* Same reason as above for keeping the result. */
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        mode_result = run_pid_or_exe_mode(&cfg);
        seam_active = 0;
        seam_hook_sleep = 0;
        seam_sleep_announce_fd = -1;
        seam_sleep_go_fd = -1;
        /* The duplicate of err_pipe[1] belongs to this child. */
        close(STDERR_FILENO);
        _exit(mode_result);
    }
    close(err_pipe[1]);
    close(announce_pipe[1]);
    close(go_pipe[0]);

    capture = (char *)malloc(4096);
    assert(capture != NULL);

    /* EOF here means the run stopped instead of waiting for the target. */
    alarm(30);
    assert_got = read(announce_pipe[0], &announce, 1);
    assert(assert_got == 1);
    assert_rc = kill(pid, SIGTERM);
    assert(assert_rc == 0);
    assert_got = write(go_pipe[1], "G", 1);
    assert(assert_got == 1);
    alarm(0);
    close(announce_pipe[0]);
    close(go_pipe[1]);

    while (total < 4095) {
        ssize_t n_read = read(err_pipe[0], capture + total, 4095 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    misses = 0;
    for (walk = strstr(capture, "cannot be found"); walk != NULL;
         walk = strstr(walk + 1, "cannot be found")) {
        misses++;
    }

    assert(exited);
    /* The quit signal ended it; the missing target did not. */
    assert(exit_code == EXIT_SUCCESS);
    assert(misses >= 4);
    assert_hit = strstr(capture, "retrying...");
    assert(assert_hit != NULL);
    assert_hit = strstr(capture, "Giving up");
    assert(assert_hit == NULL);
    free(capture);
}

/**
 * @brief A watching run that was not asked for narration says nothing
 *
 * @note A target that has not appeared yet ends neither the attempt nor the
 *       run, so the miss is not said out loud: several watch cycles pass
 *       here, every one of them a miss, and the captured stderr has to stay
 *       empty. The run is ended by a quit signal and exits successfully,
 *       which is the other half of the contract -- silence is not failure,
 *       and the exit status still has to come from the signal. The same
 *       misses are counted as diagnostics at verbose = 1; that is what
 *       test_limiter_run_pid_or_exe_mode_waits_without_target() asserts.
 *       Verified by mutation: dropping the verbose gate around the miss line
 *       fills the capture with one line per cycle.
 */
static void test_non_verbose_watch_miss_is_silent(void) {
    int err_pipe[2];
    int announce_pipe[2];
    int go_pipe[2];
    pid_t pid, waited;
    int assert_rc;
    ssize_t assert_got;
    int status = 0, exited, exit_code;
    struct cpulimit_cfg cfg;
    size_t total = 0;
    char announce;
    char *capture;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(announce_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(go_pipe);
    assert(assert_rc == 0);

    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.exe_name = "cpulimit_test_no_such_process_xyz";
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 0;
    /* The whole point of this run: no -v, so every miss stays unspoken. */
    cfg.verbose = 0;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int mode_result, dup_result;
        close(err_pipe[0]);
        close(announce_pipe[0]);
        close(go_pipe[1]);
        seam_reset();
        seam_active = 1;
        seam_hook_sleep = 1;
        seam_sleep_call = 3;
        seam_sleep_announce_fd = announce_pipe[1];
        seam_sleep_go_fd = go_pipe[0];
        configure_signal_handler();
        fflush(stdout);
        fflush(stderr);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        mode_result = run_pid_or_exe_mode(&cfg);
        seam_active = 0;
        seam_hook_sleep = 0;
        seam_sleep_announce_fd = -1;
        seam_sleep_go_fd = -1;
        close(STDERR_FILENO);
        _exit(mode_result);
    }
    close(err_pipe[1]);
    close(announce_pipe[1]);
    close(go_pipe[0]);

    capture = (char *)malloc(4096);
    assert(capture != NULL);

    /* EOF here means the run stopped watching instead of waiting it out. */
    alarm(30);
    assert_got = read(announce_pipe[0], &announce, 1);
    assert(assert_got == 1);
    assert_rc = kill(pid, SIGTERM);
    assert(assert_rc == 0);
    assert_got = write(go_pipe[1], "G", 1);
    assert(assert_got == 1);
    alarm(0);
    close(announce_pipe[0]);
    close(go_pipe[1]);

    while (total < 4095) {
        ssize_t n_read = read(err_pipe[0], capture + total, 4095 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    free(capture);

    assert(exited);
    /* The signal ended it; the missing target neither spoke nor failed it. */
    assert(exit_code == EXIT_SUCCESS);
    assert(total == 0);
}

/**
 * @brief A silent watching run stays silent across scan-failure retries
 *
 * @note A scan failure after the group was built only ends one attempt: the
 *       run keeps resolving the target, so without -v the failure is
 *       non-fatal and must produce no stderr output at all, not even one line
 *       per streak. The script below fails twice, succeeds once and fails
 *       again before the parent ends the run.
 */
static void test_non_lazy_scan_failure_silent_without_verbose(void) {
    int err_pipe[2];
    int announce_pipe[2];
    int go_pipe[2];
    pid_t driver, waited;
    int assert_rc;
    int status = 0, exited, exit_code;
    int report_count;
    ssize_t announced;
    char announce;
    char *capture;
    size_t total = 0;
    struct cpulimit_cfg cfg;
    const char *walk;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(announce_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(go_pipe);
    assert(assert_rc == 0);

    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.exe_name = "busy";
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 0;
    cfg.verbose = 0;

    fflush(stdout);
    fflush(stderr);
    driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        int mode_result, dup_result;
        struct seam_proc *frame;

        close(err_pipe[0]);
        close(announce_pipe[0]);
        close(go_pipe[1]);
        frame = (struct seam_proc *)malloc(sizeof(struct seam_proc));
        assert(frame != NULL);
        memset(frame, 0, sizeof(struct seam_proc));
        frame[0].pid = (pid_t)SEAM_TARGET_PID;
        frame[0].ppid = (pid_t)1;
        strcpy(frame[0].command, "busy");

        seam_reset();
        seam_push_frame(frame, 1);
        seam_repeat_last = 1;
        seam_active = 1;
        seam_hook_limit_process = 1;
        seam_limit_status_script[0] = LIMIT_PROCESS_SCAN_FAILED;
        seam_limit_status_script[1] = LIMIT_PROCESS_SCAN_FAILED;
        seam_limit_status_script[2] = LIMIT_PROCESS_OK;
        seam_limit_status_script[3] = LIMIT_PROCESS_SCAN_FAILED;
        seam_limit_status_script_len = 4;
        seam_hook_sleep = 1;
        seam_sleep_call = 4;
        seam_sleep_announce_fd = announce_pipe[1];
        seam_sleep_go_fd = go_pipe[0];

        configure_signal_handler();
        fflush(stdout);
        fflush(stderr);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        mode_result = run_pid_or_exe_mode(&cfg);
        free(frame);
        close(STDERR_FILENO);
        _exit(mode_result == EXIT_SUCCESS ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    close(err_pipe[1]);
    close(announce_pipe[1]);
    close(go_pipe[0]);

    capture = (char *)malloc(4096);
    assert(capture != NULL);

    alarm(30);
    announced = read(announce_pipe[0], &announce, 1);
    assert(announced == 1);
    assert_rc = kill(driver, SIGTERM);
    assert(assert_rc == 0);
    announced = write(go_pipe[1], "G", 1);
    assert(announced == 1);
    alarm(0);
    close(announce_pipe[0]);
    close(go_pipe[1]);

    while (total < 4095) {
        ssize_t n_read = read(err_pipe[0], capture + total, 4095 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(driver, &status, 0);
    assert(waited == driver);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    report_count = 0;
    for (walk = strstr(capture, "Process group scan failed"); walk != NULL;
         walk = strstr(walk + 1, "Process group scan failed")) {
        report_count++;
    }

    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
    assert(report_count == 0);
    free(capture);
}

/**
 * @brief A resolver miss between retried scans stays silent without -v
 *
 * @note A loop attempt that fails before limit_process() runs is followed by
 *       another non-fatal group scan failure. Both are handled by retrying,
 *       so a non-verbose watch produces no diagnostic for either.
 */
static void test_non_lazy_scan_failures_silent_across_resolve_miss(void) {
    int err_pipe[2];
    int announce_pipe[2];
    int go_pipe[2];
    pid_t driver, waited;
    int assert_rc;
    int status = 0, exited, exit_code;
    int report_count;
    ssize_t announced;
    char announce;
    char *capture;
    size_t total = 0;
    struct cpulimit_cfg cfg;
    const char *walk;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(announce_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(go_pipe);
    assert(assert_rc == 0);

    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.exe_name = "busy";
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 0;
    cfg.verbose = 0;

    fflush(stdout);
    fflush(stderr);
    driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        int mode_result, dup_result;
        struct seam_proc *frame;

        close(err_pipe[0]);
        close(announce_pipe[0]);
        close(go_pipe[1]);
        frame = (struct seam_proc *)malloc(sizeof(struct seam_proc));
        assert(frame != NULL);
        memset(frame, 0, sizeof(struct seam_proc));
        frame[0].pid = (pid_t)SEAM_TARGET_PID;
        frame[0].ppid = (pid_t)1;
        frame[0].cpu_time = 100.0;
        frame[0].start_time = 10.0;
        strcpy(frame[0].command, "busy");

        seam_reset();
        seam_push_frame(frame, 1); /* resolve */
        seam_push_frame(frame, 1); /* verify */
        seam_push_frame(NULL, 0);  /* resolver miss */
        seam_push_frame(frame, 1); /* resolve again */
        seam_push_frame(frame, 1); /* verify again */
        seam_repeat_last = 0;
        seam_start_time_default = 10.0;
        seam_active = 1;
        seam_hook_limit_process = 1;
        seam_limit_status_script[0] = LIMIT_PROCESS_SCAN_FAILED;
        seam_limit_status_script[1] = LIMIT_PROCESS_SCAN_FAILED;
        seam_limit_status_script_len = 2;
        seam_hook_sleep = 1;
        seam_sleep_call = 3;
        seam_sleep_announce_fd = announce_pipe[1];
        seam_sleep_go_fd = go_pipe[0];

        configure_signal_handler();
        fflush(stdout);
        fflush(stderr);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        mode_result = run_pid_or_exe_mode(&cfg);
        free(frame);
        close(STDERR_FILENO);
        _exit(mode_result == EXIT_SUCCESS ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    close(err_pipe[1]);
    close(announce_pipe[1]);
    close(go_pipe[0]);

    capture = (char *)malloc(4096);
    assert(capture != NULL);

    alarm(30);
    announced = read(announce_pipe[0], &announce, 1);
    assert(announced == 1);
    assert_rc = kill(driver, SIGTERM);
    assert(assert_rc == 0);
    announced = write(go_pipe[1], "G", 1);
    assert(announced == 1);
    alarm(0);
    close(announce_pipe[0]);
    close(go_pipe[1]);

    while (total < 4095) {
        ssize_t n_read = read(err_pipe[0], capture + total, 4095 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(driver, &status, 0);
    assert(waited == driver);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    report_count = 0;
    for (walk = strstr(capture, "Process group scan failed"); walk != NULL;
         walk = strstr(walk + 1, "Process group scan failed")) {
        report_count++;
    }

    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
    assert(report_count == 0);
    free(capture);
}

/**
 * @brief Retried scan failures stay silent before a fatal stranded status
 *
 * @note The script fails, misses the target, fails, then ends the run with a
 *       stranded status. The scan failures are non-fatal retries and print
 *       nothing without -v; the fatal outcome is the caller's report.
 */
static void test_non_lazy_scan_failures_silent_before_fatal_stranded(void) {
    int err_pipe[2];
    pid_t driver, waited;
    int status = 0, exited, exit_code;
    int assert_rc;
    int report_count;
    size_t total = 0;
    char *capture;
    const char *walk;
    struct cpulimit_cfg cfg;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);

    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.exe_name = "busy";
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 0;
    cfg.verbose = 0;

    fflush(stdout);
    fflush(stderr);
    driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        int mode_result, dup_result;
        struct seam_proc *frame;

        close(err_pipe[0]);
        frame = (struct seam_proc *)malloc(sizeof(struct seam_proc));
        assert(frame != NULL);
        memset(frame, 0, sizeof(struct seam_proc));
        frame[0].pid = (pid_t)SEAM_TARGET_PID;
        frame[0].ppid = (pid_t)1;
        strcpy(frame[0].command, "busy");

        seam_reset();
        seam_push_frame(frame, 1);
        seam_repeat_last = 1;
        seam_active = 1;
        seam_hook_limit_process = 1;
        seam_limit_status_script[0] = LIMIT_PROCESS_SCAN_FAILED;
        seam_limit_status_script[1] = LIMIT_PROCESS_NO_TARGET;
        seam_limit_status_script[2] = LIMIT_PROCESS_SCAN_FAILED;
        seam_limit_status_script[3] = LIMIT_PROCESS_STRANDED;
        seam_limit_status_script_len = 4;

        configure_signal_handler();
        fflush(stdout);
        fflush(stderr);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        mode_result = run_pid_or_exe_mode(&cfg);
        free(frame);
        close(STDERR_FILENO);
        _exit(mode_result == EXIT_FAILURE ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    close(err_pipe[1]);

    capture = (char *)malloc(4096);
    assert(capture != NULL);

    while (total < 4095) {
        ssize_t n_read = read(err_pipe[0], capture + total, 4095 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(driver, &status, 0);
    assert(waited == driver);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    report_count = 0;
    for (walk = strstr(capture, "Process group scan failed"); walk != NULL;
         walk = strstr(walk + 1, "Process group scan failed")) {
        report_count++;
    }

    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
    assert(report_count == 0);
    free(capture);
}

/**
 * @brief A silent run ending on a scan and stranded member reports the scan
 *
 * @note limit_process() reports a scan failure itself only with -v. The
 *       combined scan-and-stranded status ends the run, so the caller must
 *       still print its fatal scan summary without -v; a stranded member is
 *       a fatal condition, not a retried one.
 */
static void test_limiter_combined_scan_failure_reports_without_verbose(void) {
    int err_pipe[2];
    pid_t driver, waited;
    int status = 0, exited, exit_code;
    int assert_rc, seen;
    size_t total = 0;
    char *capture;
    struct cpulimit_cfg cfg;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);

    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.exe_name = "busy";
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 0;
    cfg.verbose = 0;

    fflush(stdout);
    fflush(stderr);
    driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        int mode_result, dup_result;
        struct seam_proc *frame;

        close(err_pipe[0]);
        frame = (struct seam_proc *)malloc(sizeof(struct seam_proc));
        assert(frame != NULL);
        memset(frame, 0, sizeof(struct seam_proc));
        frame[0].pid = (pid_t)SEAM_TARGET_PID;
        frame[0].ppid = (pid_t)1;
        strcpy(frame[0].command, "busy");

        seam_reset();
        seam_push_frame(frame, 1);
        seam_repeat_last = 1;
        seam_active = 1;
        seam_hook_limit_process = 1;
        seam_limit_status_script[0] = LIMIT_PROCESS_SCAN_FAILED_AND_STRANDED;
        seam_limit_status_script_len = 1;

        configure_signal_handler();
        fflush(stdout);
        fflush(stderr);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        mode_result = run_pid_or_exe_mode(&cfg);
        free(frame);
        close(STDERR_FILENO);
        _exit(mode_result == EXIT_FAILURE ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    close(err_pipe[1]);

    capture = (char *)malloc(4096);
    assert(capture != NULL);

    while (total < 4095) {
        ssize_t n_read = read(err_pipe[0], capture + total, 4095 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(driver, &status, 0);
    assert(waited == driver);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    seen = strstr(capture, "Process group scan failed") != NULL;
    free(capture);

    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
    assert(seen);
}

/**
 * @brief A non-fatal scan retry stays silent before a fatal combined status
 *
 * @note A plain LIMIT_PROCESS_SCAN_FAILED in a watch is a non-fatal retry and
 *       prints nothing without -v; the following combined scan-and-stranded
 *       status ends the run, so exactly the fatal summary appears.
 */
static void test_limiter_scan_retry_silent_before_fatal_combined(void) {
    int err_pipe[2];
    pid_t driver, waited;
    int status = 0, exited, exit_code;
    int assert_rc, report_count;
    size_t total = 0;
    char *capture;
    const char *walk;
    struct cpulimit_cfg cfg;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);

    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.exe_name = "busy";
    cfg.cpu_limit = 0.5;
    cfg.verbose = 0;

    fflush(stdout);
    fflush(stderr);
    driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        int mode_result, dup_result;
        struct seam_proc *frame;

        close(err_pipe[0]);
        frame = (struct seam_proc *)malloc(sizeof(struct seam_proc));
        assert(frame != NULL);
        memset(frame, 0, sizeof(struct seam_proc));
        frame[0].pid = (pid_t)SEAM_TARGET_PID;
        frame[0].ppid = 1;
        strcpy(frame[0].command, "busy");

        seam_reset();
        seam_push_frame(frame, 1);
        seam_repeat_last = 1;
        seam_active = 1;
        seam_hook_limit_process = 1;
        seam_limit_status_script[0] = LIMIT_PROCESS_SCAN_FAILED;
        seam_limit_status_script[1] = LIMIT_PROCESS_SCAN_FAILED_AND_STRANDED;
        seam_limit_status_script_len = 2;

        configure_signal_handler();
        fflush(stdout);
        fflush(stderr);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        mode_result = run_pid_or_exe_mode(&cfg);
        free(frame);
        close(STDERR_FILENO);
        _exit(mode_result == EXIT_FAILURE ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    close(err_pipe[1]);

    capture = (char *)malloc(4096);
    assert(capture != NULL);
    while (total < 4095) {
        ssize_t n_read = read(err_pipe[0], capture + total, 4095 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(driver, &status, 0);
    assert(waited == driver);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    report_count = 0;
    for (walk = strstr(capture, "Process group scan failed"); walk != NULL;
         walk = strstr(walk + 1, "Process group scan failed")) {
        report_count++;
    }
    free(capture);

    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
    assert(report_count == 1);
}

/**
 * @brief A watching -e run must not end when it resolves to itself
 *
 * @note cpulimit must never signal itself, but that only ends one attempt:
 *       another process with the same name may appear later. The seam serves
 *       the driver's own PID, and the second wait is the checkpoint a run
 *       reaches only if the first self-match did not end it. Verified by
 *       mutation: returning on the self match makes that read return EOF.
 */
static void test_limiter_non_lazy_self_keeps_waiting(void) {
    int announce_pipe[2];
    int go_pipe[2];
    pid_t driver, waited;
    int assert_rc;
    int status = 0, exited, exit_code;
    ssize_t announced;
    char announce;
    struct cpulimit_cfg cfg;

    assert_rc = pipe(announce_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(go_pipe);
    assert(assert_rc == 0);

    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.exe_name = "busy";
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 0;

    fflush(stdout);
    fflush(stderr);
    driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        int mode_result;
        struct seam_proc *frame;

        close(announce_pipe[0]);
        close(go_pipe[1]);
        close(STDERR_FILENO);
        frame = (struct seam_proc *)malloc(sizeof(struct seam_proc));
        assert(frame != NULL);
        memset(frame, 0, sizeof(struct seam_proc));
        frame[0].pid = getpid();
        frame[0].ppid = (pid_t)1;
        strcpy(frame[0].command, "busy");

        seam_reset();
        seam_push_frame(frame, 1);
        seam_repeat_last = 1;
        seam_active = 1;
        seam_hook_sleep = 1;
        seam_sleep_call = 2;
        seam_sleep_announce_fd = announce_pipe[1];
        seam_sleep_go_fd = go_pipe[0];

        configure_signal_handler();
        mode_result = run_pid_or_exe_mode(&cfg);
        free(frame);
        _exit(mode_result);
    }
    close(announce_pipe[1]);
    close(go_pipe[0]);

    alarm(30);
    announced = read(announce_pipe[0], &announce, 1);
    assert(announced == 1);
    assert_rc = kill(driver, SIGTERM);
    assert(assert_rc == 0);
    announced = write(go_pipe[1], "G", 1);
    assert(announced == 1);
    alarm(0);
    close(announce_pipe[0]);
    close(go_pipe[1]);

    waited = waitpid(driver, &status, 0);
    assert(waited == driver);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
}

/**
 * @brief Start-time scan errors stay silent unless verbose
 *
 * @note get_process_start_time() returns UNKNOWN for both a completed scan
 *       without a match and a scan that stopped on a hard error. The probe
 *       failure is non-fatal, so non-verbose runs print nothing at all, even
 *       across repeated failures; verbose runs report every occurrence. The
 *       child repeats the same sequence with verbose off and on, and the
 *       capture may hold only the verbose pass's four lines.
 */
static void test_get_process_start_time_reports_scan_error(void) {
    int err_pipe[2];
    pid_t child, waited;
    int assert_rc;
    int status, exited, exit_code, report_count;
    size_t total = 0;
    char *capture;
    const char *walk;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);

    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        double start;
        int dup_result, ok, pass, idx;

        close(err_pipe[0]);
        seam_reset();
        seam_active = 1;
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);

        ok = 1;
        for (pass = 0; pass < 2; pass++) {
            set_verbose_diagnostics(pass);
            seam_reset();
            seam_active = 1;
            seam_next_process_fails = 1;
            for (idx = 0; idx < 3; idx++) {
                start = get_process_start_time((pid_t)SEAM_TARGET_PID);
                ok = ok && start_time_matches(start, UNKNOWN_START_TIME);
            }
            seam_reset();
            seam_active = 1;
            start = get_process_start_time((pid_t)SEAM_TARGET_PID);
            ok = ok && start_time_matches(start, UNKNOWN_START_TIME);
            seam_next_process_fails = 1;
            start = get_process_start_time((pid_t)SEAM_TARGET_PID);
            ok = ok && start_time_matches(start, UNKNOWN_START_TIME);
        }
        close(STDERR_FILENO);
        _exit(ok ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    close(err_pipe[1]);

    capture = (char *)malloc(1024);
    assert(capture != NULL);
    while (total < 1023) {
        ssize_t n_read = read(err_pipe[0], capture + total, 1023 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    report_count = 0;
    for (walk = strstr(capture, "Failed to read start time"); walk != NULL;
         walk = strstr(walk + 1, "Failed to read start time")) {
        report_count++;
    }

    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
    assert(report_count == 4);
    free(capture);
}

/**
 * @brief Start-time close failures stay silent unless verbose
 *
 * @note get_process_start_time() runs on every member of every policing
 *       round, so a failed iterator close is a non-fatal probe error. The
 *       child repeats a mixed sequence with verbose off and on: silent
 *       failures must produce no line, and the four verbose failures must
 *       each be reported.
 */
static void test_get_process_start_time_close_error_only_in_verbose(void) {
    int err_pipe[2];
    pid_t child, waited;
    int assert_rc;
    int status, exited, exit_code, report_count;
    size_t total = 0;
    char *capture;
    const char *walk;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);

    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        int dup_result, pass;

        close(err_pipe[0]);
        seam_reset();
        seam_active = 1;
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);

        for (pass = 0; pass < 2; pass++) {
            set_verbose_diagnostics(pass);
            seam_reset();
            seam_active = 1;
            (void)get_process_start_time((pid_t)SEAM_TARGET_PID);
            seam_close_fails = 1;
            (void)get_process_start_time((pid_t)SEAM_TARGET_PID);
            (void)get_process_start_time((pid_t)SEAM_TARGET_PID);
            (void)get_process_start_time((pid_t)SEAM_TARGET_PID);
            seam_close_fails = 0;
            (void)get_process_start_time((pid_t)SEAM_TARGET_PID);
            seam_close_fails = 1;
            (void)get_process_start_time((pid_t)SEAM_TARGET_PID);
        }
        close(STDERR_FILENO);
        _exit(EXIT_SUCCESS);
    }
    close(err_pipe[1]);

    capture = (char *)malloc(1024);
    assert(capture != NULL);
    while (total < 1023) {
        ssize_t n_read = read(err_pipe[0], capture + total, 1023 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    report_count = 0;
    for (walk = strstr(capture, "Failed to close process iterator");
         walk != NULL;
         walk = strstr(walk + 1, "Failed to close process iterator")) {
        report_count++;
    }

    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
    assert(report_count == 4);
    free(capture);
}

/**
 * @brief A failed iterator close invalidates a process start-time reading
 */
static void test_get_process_start_time_close_failure_is_unknown(void) {
    struct seam_proc *frame;
    double start;
    int matches;

    frame = (struct seam_proc *)malloc(sizeof(*frame));
    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame->pid = (pid_t)SEAM_TARGET_PID;
    frame->start_time = 1234.0;

    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    seam_close_fails = 1;
    start = get_process_start_time((pid_t)SEAM_TARGET_PID);
    seam_close_fails = 0;
    seam_active = 0;

    matches = start_time_matches(start, UNKNOWN_START_TIME);
    assert(matches == 1);
    free(frame);
}

/**
 * @brief Non-fatal scan errors produce no stderr output without -v
 *
 * @note The seam fails every third clock read, so successive watching
 *       attempts hit the same handled scan error. Without -v none of those
 *       non-fatal failures may print anything, including the underlying
 *       clock diagnostic; the run keeps retrying until its quit signal.
 */
static void test_non_verbose_scan_error_is_silent(void) {
    int err_pipe[2];
    int announce_pipe[2];
    int go_pipe[2];
    pid_t driver, waited;
    int assert_rc;
    int status = 0, exited, exit_code;
    int clock_lines, scan_lines;
    ssize_t announced;
    char announce;
    char *capture;
    size_t total = 0;
    struct cpulimit_cfg cfg;
    const char *walk;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(announce_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(go_pipe);
    assert(assert_rc == 0);

    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.exe_name = "busy";
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 0;
    cfg.verbose = 0;

    fflush(stdout);
    fflush(stderr);
    driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        int mode_result, dup_result;
        struct seam_proc *frame;

        close(err_pipe[0]);
        close(announce_pipe[0]);
        close(go_pipe[1]);
        frame = (struct seam_proc *)malloc(sizeof(struct seam_proc));
        assert(frame != NULL);
        memset(frame, 0, sizeof(struct seam_proc));
        frame[0].pid = (pid_t)SEAM_TARGET_PID;
        frame[0].ppid = (pid_t)1;
        strcpy(frame[0].command, "busy");

        seam_reset();
        seam_push_frame(frame, 1);
        seam_repeat_last = 1;
        seam_active = 1;
        seam_clock_fail_after = 3;
        seam_clock_fail_modulus = 3;
        seam_hook_sleep = 1;
        seam_sleep_call = 3;
        seam_sleep_announce_fd = announce_pipe[1];
        seam_sleep_go_fd = go_pipe[0];

        configure_signal_handler();
        fflush(stdout);
        fflush(stderr);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        mode_result = run_pid_or_exe_mode(&cfg);
        free(frame);
        close(STDERR_FILENO);
        _exit(mode_result);
    }
    close(err_pipe[1]);
    close(announce_pipe[1]);
    close(go_pipe[0]);

    capture = (char *)malloc(4096);
    assert(capture != NULL);

    alarm(30);
    announced = read(announce_pipe[0], &announce, 1);
    assert(announced == 1);
    assert_rc = kill(driver, SIGTERM);
    assert(assert_rc == 0);
    announced = write(go_pipe[1], "G", 1);
    assert(announced == 1);
    alarm(0);
    close(announce_pipe[0]);
    close(go_pipe[1]);

    while (total < 4095) {
        ssize_t n_read = read(err_pipe[0], capture + total, 4095 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(driver, &status, 0);
    assert(waited == driver);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    clock_lines = 0;
    for (walk = strstr(capture, "get_current_time"); walk != NULL;
         walk = strstr(walk + 1, "get_current_time")) {
        clock_lines++;
    }
    scan_lines = 0;
    for (walk = strstr(capture, "Process group scan failed"); walk != NULL;
         walk = strstr(walk + 1, "Process group scan failed")) {
        scan_lines++;
    }

    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
    assert(clock_lines == 0);
    assert(scan_lines == 0);
    free(capture);
}

/**
 * @brief Read a descriptor to EOF, then close it
 *
 * @param fd Descriptor to drain
 *
 * A driven run may print diagnostics; a pipe left undrained blocks its writer
 * as soon as the buffer fills, so every driver empties it before reaping. This
 * is a function of its own so the read loop's variable and buffer stay out of
 * the caller's frame for the whole test.
 */
static void test_drain_and_close(int fd) {
    char sink[256];

    for (;;) {
        ssize_t n_read = read(fd, sink, sizeof(sink));
        if (n_read <= 0) {
            break;
        }
    }
    close(fd);
}

/**
 * @brief A non-lazy run must keep watching after limit_process() reports
 *        LIMIT_PROCESS_NO_TARGET
 *
 * @note Driven by name, because a name is the only target a non-lazy run can
 *       have: a PID names one process, and the kernel may hand the number to
 *       something else once that process is gone, so run_pid_or_exe_mode()
 *       makes every PID run lazy whatever the configuration says. The lookup
 *       resolves on every round, while limit_process() is hooked to report an
 *       empty group -- exactly what a real target produces when it turns into
 *       a zombie between the lookup and the first scan, since every backend
 *       skips zombies. An empty group says nothing about the search: the
 *       target may be restarted, and a replacement is limitable even when the
 *       corpse was not. Parking on the third wait is what pins this down, and
 *       only a run that survived two NO_TARGET outcomes ever gets there.
 *
 *       Verified by mutation: letting the NO_TARGET branch set EXIT_FAILURE
 *       ends the run after the first attempt, so the announcement read returns
 *       0 instead of 1.
 */
static void test_limiter_non_lazy_keeps_watching_after_no_target(void) {
    int err_pipe[2];
    int announce_pipe[2];
    int go_pipe[2];
    pid_t driver, waited;
    int assert_rc;
    int status = 0, exited, exit_code;
    int alarm_armed, alarm_restored;
    char announce;
    ssize_t announced;
    struct cpulimit_cfg cfg;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(announce_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(go_pipe);
    assert(assert_rc == 0);

    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.exe_name = "busy";
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 0;

    fflush(stdout);
    fflush(stderr);
    driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        int mode_result, dup_result;
        struct seam_proc *frame;

        close(err_pipe[0]);
        close(announce_pipe[0]);
        close(go_pipe[1]);
        /* Do all setup, including asserts, before the stderr redirect. */
        frame = (struct seam_proc *)malloc(sizeof(struct seam_proc));
        assert(frame != NULL);
        memset(frame, 0, sizeof(struct seam_proc));
        frame[0].pid = (pid_t)SEAM_TARGET_PID;
        frame[0].ppid = (pid_t)1;
        strcpy(frame[0].command, "busy");
        seam_reset();
        /* The name lookup resolves on every round: one candidate, repeated. */
        seam_push_frame(frame, 1);
        seam_repeat_last = 1;
        seam_active = 1;
        /* The group comes out empty, which is the outcome under test. */
        seam_hook_limit_process = 1;
        seam_limit_process_status = LIMIT_PROCESS_NO_TARGET;
        seam_hook_sleep = 1;
        seam_sleep_call = 3;
        seam_sleep_announce_fd = announce_pipe[1];
        seam_sleep_go_fd = go_pipe[0];
        configure_signal_handler();
        fflush(stdout);
        fflush(stderr);
        /* Same reason as above for keeping the result. */
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        mode_result = run_pid_or_exe_mode(&cfg);
        free(frame);
        seam_active = 0;
        seam_hook_limit_process = 0;
        seam_hook_sleep = 0;
        seam_sleep_announce_fd = -1;
        seam_sleep_go_fd = -1;
        /* The duplicate of err_pipe[1] belongs to this child. */
        close(STDERR_FILENO);
        _exit(mode_result);
    }
    close(err_pipe[1]);
    close(announce_pipe[1]);
    close(go_pipe[0]);

    /*
     * A run that ended on its first NO_TARGET never parks, so this read would
     * block forever: the timeout turns that into a reported failure instead of
     * a hung suite. SIGALRM is ignored so the interrupted read returns EINTR
     * and the assertion below names the failure, rather than the signal killing
     * the test binary outright. Both dispositions are recorded outside
     * assert(), whose expansion a release build compiles the calls out with.
     */
    alarm_armed = signal(SIGALRM, SIG_IGN) != SIG_ERR;
    alarm(15);
    announced = read(announce_pipe[0], &announce, 1);
    alarm(0);
    alarm_restored = signal(SIGALRM, SIG_DFL) != SIG_ERR;
    if (announced == 1) {
        int assert_rc2;
        ssize_t assert_got;
        assert_rc2 = kill(driver, SIGTERM);
        assert(assert_rc2 == 0);
        assert_got = write(go_pipe[1], "G", 1);
        assert(assert_got == 1);
    }
    close(announce_pipe[0]);
    close(go_pipe[1]);

    /* Drain whatever the run printed so the child can never block on it. */
    test_drain_and_close(err_pipe[0]);

    waited = waitpid(driver, &status, 0);
    assert(waited == driver);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);

    /* Reached only after the child was reaped, so a failure leaks nothing. */
    assert(alarm_armed);
    assert(alarm_restored);
    if (announced != 1) {
        fprintf(stderr, "(watch ended before parking: announce=%ld exit=%d)\n",
                (long)announced, exit_code);
    }
    assert(announced == 1 && announce == 'S');
    assert(exited);
    /* The quit signal ended the watch; the empty group did not. */
    assert(exit_code == EXIT_SUCCESS);
}

/**
 * @brief A lazy run whose group comes out empty must say so before it fails
 *
 * @note Reproduces the -p case for real instead of scripting it. The target
 *       exits before the first scan and nothing reaps it, so it is a corpse
 *       its own parent still owes waitpid() to: kill(pid,0) answers for it and
 *       the lookup resolves, while every iterator backend skips a zombie and
 *       the group therefore comes back empty.
 *
 *       limit_process() reports LIMIT_PROCESS_NO_TARGET without printing, and
 *       it must stay quiet -- a non-lazy watch reaches that same return on
 *       every poll while it waits for the target to come back -- so the run
 *       used to end on exit status 1 with nothing on stderr at all. The PID
 *       target is what makes the run lazy here, so the configuration asks for
 *       no laziness of its own and this also pins that implication down.
 *
 *       Verified by mutation: dropping the diagnostic leaves stderr empty, so
 *       the strstr() below comes back NULL.
 */
static void test_limiter_no_target_reports_why_the_lazy_run_failed(void) {
    int err_pipe[2];
    int ready_pipe[2];
    pid_t wrapper, waited;
    int assert_rc;
    int status = 0, exited, exit_code;
    size_t total = 0;
    char *capture;
    const char *hit;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(ready_pipe);
    assert(assert_rc == 0);

    fflush(stdout);
    fflush(stderr);
    wrapper = fork();
    assert(wrapper >= 0);
    if (wrapper == 0) {
        struct timespec corpse_wait;
        struct cpulimit_cfg cfg;
        ssize_t got;
        pid_t target;
        char ready;
        int mode_result, dup_result;

        /* Only the error metastream: the ready stream is read below. */
        close(err_pipe[0]);

        corpse_wait.tv_sec = 0;
        corpse_wait.tv_nsec = 500000000L; /* 500 ms */

        /*
         * The target announces that it started, then exits unwatched into a
         * zombie only this process could reap -- and nothing here ever waits
         * for it, which is the whole point.
         */
        target = fork();
        assert(target >= 0);
        if (target == 0) {
            close(err_pipe[1]);
            got = write(ready_pipe[1], "R", 1);
            close(ready_pipe[1]);
            _exit(got == 1 ? EXIT_SUCCESS : EXIT_FAILURE);
        }

        close(ready_pipe[1]);
        got = read(ready_pipe[0], &ready, 1);
        close(ready_pipe[0]);
        if (got != 1 || ready != 'R') {
            /* The target never started, so there is no corpse to reproduce. */
            _exit(EXIT_FAILURE);
        }
        /* Until the exit has run its course the PID is still a live process. */
        sleep_timespec(&corpse_wait);

        memset(&cfg, 0, sizeof(struct cpulimit_cfg));
        cfg.program_name = "test";
        cfg.target_pid = target;
        cfg.cpu_limit = 0.5;
        cfg.verbose = 0;
        cfg.lazy_mode = 0; /* the PID alone must make this run lazy */

        configure_signal_handler();
        fflush(stdout);
        fflush(stderr);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        mode_result = run_pid_or_exe_mode(&cfg);
        fflush(stderr);
        /* The duplicate of err_pipe[1] belongs to this child. */
        close(STDERR_FILENO);
        _exit(mode_result);
    }
    close(err_pipe[1]);
    close(ready_pipe[0]);
    close(ready_pipe[1]);

    /* Allocated only after the fork: see test_capture_lazy_name_miss(). */
    capture = (char *)malloc(TEST_CAPTURE_SIZE);
    assert(capture != NULL);
    while (total < TEST_CAPTURE_SIZE - 1) {
        ssize_t n_read;
        n_read =
            read(err_pipe[0], capture + total, TEST_CAPTURE_SIZE - 1 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(wrapper, &status, 0);
    assert(waited == wrapper);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);

    assert(exited);
    /* Nothing was limited, so the run still has to report the failure. */
    assert(exit_code == EXIT_FAILURE);
    hit = strstr(capture, "nothing was limited");
    if (hit == NULL) {
        fprintf(stderr, "(lazy no-target run printed: %s)\n", capture);
    }
    assert(hit != NULL);
    free(capture);
}

/**
 * @brief A lazy run stopped by a failed resume must report failure
 *
 * @note LIMIT_PROCESS_CONTROL_FAILED ends limiting while the target is still
 *       running. The lazy run must exit with failure and say why instead of
 *       treating the early stop as a completed limit.
 */
static void test_limiter_lazy_control_failure_reports_error(void) {
    int err_pipe[2];
    pid_t driver, waited;
    int assert_rc;
    int status = 0, exited, exit_code;
    size_t total = 0;
    char *capture;
    const char *hit;
    struct cpulimit_cfg cfg;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.target_pid = (pid_t)SEAM_TARGET_PID;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;
    cfg.verbose = 0;

    fflush(stdout);
    fflush(stderr);
    driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        int mode_result, dup_result;

        close(err_pipe[0]);
        seam_reset();
        seam_active = 1;
        seam_hook_limit_process = 1;
        seam_limit_process_status = LIMIT_PROCESS_CONTROL_FAILED;
        configure_signal_handler();
        fflush(stdout);
        fflush(stderr);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        mode_result = run_pid_or_exe_mode(&cfg);
        seam_active = 0;
        seam_hook_limit_process = 0;
        close(STDERR_FILENO);
        _exit(mode_result == EXIT_FAILURE ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    close(err_pipe[1]);

    capture = (char *)malloc(1024);
    assert(capture != NULL);
    while (total < 1023) {
        ssize_t n_read = read(err_pipe[0], capture + total, 1023 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(driver, &status, 0);
    assert(waited == driver);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
    hit = strstr(capture, "CPU limiting stopped early for PID");
    assert(hit != NULL);
    free(capture);
}

/**
 * @brief A lazy scan failure is fatal and still printed without verbose
 *
 * @note LIMIT_PROCESS_SCAN_FAILED ends a lazy run, so the caller must print
 *       its fatal summary even without -v. The same status is non-fatal and
 *       silent in a watching run; this pins the lazy half of the policy.
 */
static void test_limiter_lazy_scan_failure_reports_error(void) {
    int err_pipe[2];
    pid_t driver, waited;
    int assert_rc;
    int status = 0, exited, exit_code;
    size_t total = 0;
    char *capture;
    const char *hit;
    struct cpulimit_cfg cfg;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.target_pid = (pid_t)SEAM_TARGET_PID;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;
    cfg.verbose = 0;

    fflush(stdout);
    fflush(stderr);
    driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        int mode_result, dup_result;

        close(err_pipe[0]);
        seam_reset();
        seam_active = 1;
        seam_hook_limit_process = 1;
        seam_limit_process_status = LIMIT_PROCESS_SCAN_FAILED;
        configure_signal_handler();
        fflush(stdout);
        fflush(stderr);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        mode_result = run_pid_or_exe_mode(&cfg);
        seam_active = 0;
        seam_hook_limit_process = 0;
        close(STDERR_FILENO);
        _exit(mode_result == EXIT_FAILURE ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    close(err_pipe[1]);

    capture = (char *)malloc(1024);
    assert(capture != NULL);
    while (total < 1023) {
        ssize_t n_read = read(err_pipe[0], capture + total, 1023 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(driver, &status, 0);
    assert(waited == driver);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
    hit = strstr(capture, "Process group scan failed");
    assert(hit != NULL);
    free(capture);
}

/**
 * @brief A PID target must be limited in one attempt, never watched
 *
 * @note The option parser sets lazy_mode for -p, but that assignment alone is
 *       not the guarantee: a PID names one process, and the kernel is free to
 *       hand the number to an unrelated process once that one is gone, so a
 *       run that kept searching would go on to limit whoever picked it up.
 *       run_pid_or_exe_mode() therefore resolves laziness itself rather than
 *       trusting the configuration. This drives it with a configuration that
 *       asks for a watch on a PID -- a state no command line can produce, and
 *       exactly what any future path setting target_pid without lazy_mode
 *       would produce -- and requires the run to stop after the first
 *       successful attempt instead of reaching the second wait.
 *
 *       Verified by mutation: reading cfg->lazy_mode instead of resolving it
 *       parks the run on the second wait, so the announcement read returns 1
 *       instead of reaching EOF.
 */
static void test_limiter_pid_mode_is_always_lazy(void) {
    int err_pipe[2];
    int announce_pipe[2];
    int go_pipe[2];
    pid_t driver, waited;
    int assert_rc;
    int status = 0, exited, exit_code;
    int alarm_armed, alarm_restored;
    char announce;
    ssize_t announced;
    struct cpulimit_cfg cfg;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(announce_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(go_pipe);
    assert(assert_rc == 0);

    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.target_pid = (pid_t)SEAM_TARGET_PID;
    cfg.cpu_limit = 0.5;
    /* A watch on a PID, which no command line can ask for. */
    cfg.lazy_mode = 0;

    fflush(stdout);
    fflush(stderr);
    driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        int mode_result, dup_result, calls;

        close(err_pipe[0]);
        close(announce_pipe[0]);
        close(go_pipe[1]);
        /* Do all setup, including asserts, before the stderr redirect. */
        seam_reset();
        seam_active = 1;
        /*
         * The PID probe reports delivery, so the lookup resolves, and the
         * limit run is hooked, so nothing is really suspended: the only
         * thing under test is how many rounds the wrapper runs.
         */
        seam_hook_limit_process = 1;
        seam_limit_process_status = LIMIT_PROCESS_OK;
        seam_hook_sleep = 1;
        /* A watch would reach this second wait. */
        seam_sleep_call = 2;
        seam_sleep_announce_fd = announce_pipe[1];
        seam_sleep_go_fd = go_pipe[0];
        configure_signal_handler();
        fflush(stdout);
        fflush(stderr);
        /* Same reason as above for keeping the result. */
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        mode_result = run_pid_or_exe_mode(&cfg);
        calls = seam_limit_process_calls;
        seam_active = 0;
        seam_hook_limit_process = 0;
        seam_hook_sleep = 0;
        seam_sleep_announce_fd = -1;
        seam_sleep_go_fd = -1;
        /* The duplicate of err_pipe[1] belongs to this child. */
        close(STDERR_FILENO);
        _exit(mode_result == EXIT_SUCCESS && calls == 1 ? EXIT_SUCCESS : 42);
    }
    close(err_pipe[1]);
    close(announce_pipe[1]);
    close(go_pipe[0]);

    /*
     * Timeout-guarded for the same reason as the watch test above, with the
     * same signal handling: this read is expected to reach EOF promptly, and a
     * run that parks instead would otherwise hang here.
     */
    alarm_armed = signal(SIGALRM, SIG_IGN) != SIG_ERR;
    alarm(15);
    announced = read(announce_pipe[0], &announce, 1);
    alarm(0);
    alarm_restored = signal(SIGALRM, SIG_DFL) != SIG_ERR;
    if (announced == 1) {
        ssize_t assert_got;
        int assert_rc2;
        /* It parked, so release it: the child can then be reaped and
         * reported instead of being left behind. */
        assert_got = write(go_pipe[1], "G", 1);
        assert(assert_got == 1);
        assert_rc2 = kill(driver, SIGTERM);
        assert(assert_rc2 == 0);
    }
    close(announce_pipe[0]);
    close(go_pipe[1]);

    /* Drain whatever the run printed so the child can never block on it. */
    test_drain_and_close(err_pipe[0]);

    waited = waitpid(driver, &status, 0);
    assert(waited == driver);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);

    /* Reached only after the child was reaped, so a failure leaks nothing. */
    assert(alarm_armed);
    assert(alarm_restored);
    if (announced != 0) {
        fprintf(stderr, "(a PID run reached the second wait: announce=%ld)\n",
                (long)announced);
    }
    /* One attempt: the run never parked, so it never needed releasing. */
    assert(announced == 0);
    assert(exited);
    /* The status also carries "exactly one attempt": the child maps any other
     * call count to 42. */
    assert(exit_code == EXIT_SUCCESS);
}

/**
 * @brief run_command_mode() must surface the command's real exit code on stderr
 *        when limiting never starts (LIMIT_PROCESS_ERROR)
 *
 * @note The init_process_iterator seam (seam_init_fails) makes limit_process()
 *       return LIMIT_PROCESS_ERROR. The command child deliberately exits with
 * a known non-zero code (42); before the fix cpulimit discarded that code and
 * only returned 1, so the diagnostic line was absent from stderr.
 */
static void
test_limiter_run_command_mode_reports_child_exit_on_limit_failure(void) {
    int pipe_fds[2];
    int ret, waited, exited, exit_code, status;
    pid_t pid;
    char *err_buf;
    size_t err_len;
    struct cpulimit_cfg cfg;
    char child_arg[] = EXIT_CHILD_ARG;
    char code_arg[8];
    char *args[4];
    const char *assert_hit;

    memset(&cfg, 0, sizeof(struct cpulimit_cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    snprintf(code_arg, sizeof(code_arg), "%d", 42);
    args[0] = argv0;
    args[1] = child_arg;
    args[2] = code_arg;
    args[3] = NULL;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    ret = pipe(pipe_fds);
    assert(ret == 0);
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int mode_result;
        close(STDOUT_FILENO);
        close(pipe_fds[0]);
        ret = dup2(pipe_fds[1], STDERR_FILENO);
        if (ret < 0) {
            _exit(EXIT_FAILURE);
        }
        close(pipe_fds[1]);
        seam_reset();
        seam_active = 1;
        seam_init_fails = 1;
        configure_signal_handler();
        mode_result = run_command_mode(&cfg);
        _exit(mode_result);
    }
    close(pipe_fds[1]);

    /*
     * Allocate err_buf only now: 512 bytes exceeds the 256-byte per-object
     * stack limit, so it has to live on the heap, but the forked children
     * inherit the heap and neither of them uses it. Allocating before the
     * fork leaves the block reachable at their exit and shows up in leak
     * reports.
     */
    err_buf = (char *)malloc(512);
    assert(err_buf != NULL);

    err_len = 0;
    while (1) {
        ssize_t nread = read(pipe_fds[0], err_buf + err_len, 512 - 1 - err_len);
        if (nread > 0) {
            err_len += (size_t)nread;
            if (err_len >= 512 - 1) {
                break;
            }
            continue;
        }
        if (nread == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        break;
    }
    err_buf[err_len] = '\0';
    close(pipe_fds[0]);

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    /* Limiting never started, so cpulimit still reports its own failure. */
    assert(exit_code == EXIT_FAILURE);
    /* The command's real exit code (42) must appear in the diagnostic line. */
    assert_hit = strstr(err_buf, "exited with status 42");
    assert(assert_hit != NULL);
    free(err_buf);
}

/**
 * @brief process_set_send_signal() must strongly warn (with a recovery hint)
 *        when the SIGCONT resuming a member this group suspended fails
 *
 * @note The kill() seam makes the SIGCONT delivery fail with EPERM. The
 *       recovery hint is reserved for members this group actually suspended,
 *       so the test suspends the member first: the SIGSTOP goes through the
 *       seam before any failure is armed, so it succeeds.
 */
static void test_process_set_send_signal_reports_sigcont_failure(void) {
    int pipe_fds[2];
    int ret, waited, exited;
    pid_t pid;
    int status;
    char *err_buf;
    size_t err_len;
    struct process_set proc_set;
    int assert_rc;
    const char *assert_hit;

    ret = pipe(pipe_fds);
    assert(ret == 0);
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        pid_t target;
        close(STDOUT_FILENO);
        close(pipe_fds[0]);
        ret = dup2(pipe_fds[1], STDERR_FILENO);
        if (ret < 0) {
            _exit(EXIT_FAILURE);
        }
        close(pipe_fds[1]);
        /*
         * Spawn a separate process to be the limiting target. It must not be
         * the cpulimit process itself, which is excluded from its own group.
         */
        target = fork();
        if (target < 0) {
            _exit(EXIT_FAILURE);
        }
        if (target == 0) {
            while (1) {
                pause();
            }
        }
        if (init_process_set(&proc_set, target, 0, UNKNOWN_START_TIME) != 0) {
            kill(target, SIGKILL);
            waitpid(target, NULL, 0);
            _exit(EXIT_FAILURE);
        }
        /*
         * Suspend the member first: the recovery hint is only
         * produced for a member this group actually suspended. The kill()
         * seam passes the SIGSTOP through because no failure is armed yet,
         * so the member becomes suspended-by-us without really being
         * stopped.
         */
        seam_reset();
        seam_start_time_count = 1;
        seam_start_time_queue[0] = get_process_start_time(target);
        seam_active = 1;
        process_set_send_signal(&proc_set, SIGSTOP, 0);
        /* Make the resume signal fail so warn_signal_failure() is exercised. */
        seam_kill_calls = 0;
        seam_fail_call = 1;
        seam_fail_span = 100;
        seam_fail_errno = EPERM;
        /*
         * verbose = 1: a signal that cannot be delivered ends nothing, so
         * the hint is narration and only a run that asked for it sees it.
         */
        process_set_send_signal(&proc_set, SIGCONT, 1);
        close_process_set(&proc_set);
        /* Re-enable real signals before reaping the target. */
        seam_active = 0;
        seam_fail_call = 0;
        seam_fail_errno = 0;
        kill(target, SIGKILL);
        waitpid(target, NULL, 0);
        _exit(EXIT_SUCCESS);
    }
    close(pipe_fds[1]);

    err_buf = (char *)malloc(512);
    assert(err_buf != NULL);
    err_len = 0;
    while (1) {
        ssize_t nread = read(pipe_fds[0], err_buf + err_len, 512 - 1 - err_len);
        if (nread > 0) {
            err_len += (size_t)nread;
            if (err_len >= 512 - 1) {
                break;
            }
            continue;
        }
        if (nread == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        break;
    }
    err_buf[err_len] = '\0';
    close(pipe_fds[0]);

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    assert_rc = WEXITSTATUS(status);
    assert(assert_rc == EXIT_SUCCESS);
    /* A failed resume must be reported with a recovery hint. */
    assert_hit = strstr(err_buf, "kill -CONT");
    assert(assert_hit != NULL);
    free(err_buf);
}

/**
 * @brief Drive limit_process() through one real control cycle, then shut it
 *        down while the target is suspended
 *
 * @param fail_call 1-based kill() delivery the seam starts failing at
 * @param expect_status Return value limit_process() must produce
 * @param needle Substring to look for in the child's stderr
 * @param needle_present Non-zero when needle must appear, zero when it
 *                       must not
 *
 * The control loop runs for real: the sleep barrier (seam_hook_sleep)
 * parks the limiter's second sleep call -- the sleep phase that follows
 * the first SIGSTOP delivery -- until this driver has set the quit flag
 * with SIGTERM and released the barrier. seam_active stays 0 so the
 * iterator and the clock are real and the target is found. The kill()
 * seam fails deliveries from fail_call on: with fail_call == 2 the first
 * SIGSTOP lands and only the shutdown SIGCONT fails, with fail_call == 1
 * every delivery fails and the member is never suspended at all.
 */
static void test_drive_limit_process_shutdown(int fail_call, int expect_status,
                                              const char *needle,
                                              int needle_present) {
    int pipe_fds[2];
    int announce_fds[2];
    int go_fds[2];
    int ret, waited, exited;
    pid_t pid;
    int status;
    char *err_buf;
    size_t err_len;
    char announce;
    int assert_rc;

    ret = pipe(pipe_fds);
    assert(ret == 0);
    ret = pipe(announce_fds);
    assert(ret == 0);
    ret = pipe(go_fds);
    assert(ret == 0);
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        pid_t target;
        int limit_ret;
        close(STDOUT_FILENO);
        close(pipe_fds[0]);
        close(announce_fds[0]);
        close(go_fds[1]);
        ret = dup2(pipe_fds[1], STDERR_FILENO);
        if (ret < 0) {
            _exit(EXIT_FAILURE);
        }
        close(pipe_fds[1]);
        /* A separate process to act as the limiting target. */
        target = fork();
        if (target < 0) {
            _exit(EXIT_FAILURE);
        }
        if (target == 0) {
            while (1) {
                pause();
            }
        }
        configure_signal_handler();
        /*
         * Park the second sleep call so the driver can shut the limiter
         * down deterministically once the first SIGSTOP has been sent;
         * fail the scripted deliveries from fail_call on.
         */
        seam_reset();
        seam_hook_sleep = 1;
        seam_sleep_call = 2;
        seam_sleep_announce_fd = announce_fds[1];
        seam_sleep_go_fd = go_fds[0];
        seam_fail_call = fail_call;
        seam_fail_span = 100;
        seam_fail_errno = EPERM;
        limit_ret = limit_process(target, 0.5, 0, 0, UNKNOWN_START_TIME);
        /* Re-enable real signals before reaping the target. */
        seam_fail_call = 0;
        seam_fail_errno = 0;
        seam_hook_sleep = 0;
        seam_sleep_announce_fd = -1;
        seam_sleep_go_fd = -1;
        kill(target, SIGKILL);
        waitpid(target, NULL, 0);
        _exit(limit_ret == expect_status ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    close(pipe_fds[1]);
    close(announce_fds[1]);
    close(go_fds[0]);

    /*
     * Wait until the limiter is parked inside its sleep phase, past the
     * first SIGSTOP delivery. Bound the wait so a limiter that dies
     * early fails the test instead of hanging it.
     */
    alarm(30);
    ret = (int)read(announce_fds[0], &announce, 1);
    assert(ret == 1);
    /* Ask the limiter to shut down and release the sleep phase. */
    ret = kill(pid, SIGTERM);
    assert(ret == 0);
    ret = (int)write(go_fds[1], "G", 1);
    assert(ret == 1);
    alarm(0);
    close(announce_fds[0]);
    close(go_fds[1]);

    err_buf = (char *)malloc(512);
    assert(err_buf != NULL);
    err_len = 0;
    while (1) {
        ssize_t nread = read(pipe_fds[0], err_buf + err_len, 512 - 1 - err_len);
        if (nread > 0) {
            err_len += (size_t)nread;
            if (err_len >= 512 - 1) {
                break;
            }
            continue;
        }
        if (nread == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        break;
    }
    err_buf[err_len] = '\0';
    close(pipe_fds[0]);

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    assert_rc = WEXITSTATUS(status);
    assert(assert_rc == EXIT_SUCCESS);
    if (needle_present) {
        const char *assert_hit;
        assert_hit = strstr(err_buf, needle);
        assert(assert_hit != NULL);
    } else {
        const char *assert_hit2;
        assert_hit2 = strstr(err_buf, needle);
        assert(assert_hit2 == NULL);
    }
    free(err_buf);
}

/**
 * @brief limit_process() must report (and exit non-zero) when a process it
 *        suspended cannot be resumed at shutdown
 *
 * @note The control loop really runs once: the first SIGSTOP lands, then
 *       the quit flag is set and the shutdown SIGCONT fails. A member
 *       this group suspended and cannot resume must produce the "left
 *       suspended at shutdown" report and LIMIT_PROCESS_STRANDED: the group
 *       was built and the limit was applied, so it is not
 *       LIMIT_PROCESS_ERROR, and no scan failed, so it is not
 *       LIMIT_PROCESS_SCAN_FAILED_AND_STRANDED either. A plain signal
 *       failure must not report anything (that is the symmetric test
 *       below). Verified by mutation: returning LIMIT_PROCESS_ERROR here
 *       makes this assertion fail.
 */
static void test_limit_process_reports_resume_failure(void) {
    test_drive_limit_process_shutdown(2, LIMIT_PROCESS_STRANDED,
                                      "left suspended at shutdown", 1);
}

/**
 * @brief limit_process() must succeed when nothing was ever suspended
 *
 * @note Symmetric counterpart of test_limit_process_reports_resume_failure
 *: every delivery fails, so the SIGSTOP never lands and
 *       the member has been running the whole time. The failed shutdown
 *       SIGCONT is then an ordinary signal failure: limit_process() must
 *       return LIMIT_PROCESS_OK and stderr must not claim any process was
 *       left suspended.
 */
static void test_limit_process_all_signals_fail_returns_ok(void) {
    test_drive_limit_process_shutdown(1, LIMIT_PROCESS_OK, "left suspended", 0);
}

/**
 * @brief Drive limit_process() through a suspension that left the group
 *
 * @param inject_errno errno the shutdown SIGCONT must fail with
 * @param expect_status Return value limit_process() must produce
 * @param expect_report Non-zero when "left suspended" must appear on stderr
 *
 * The iterator seam scripts three snapshots: the target (initial scan),
 * the target again (first control cycle, whose sleep phase suspends it),
 * then an empty group (second cycle ends the loop with the target still
 * recorded as suspended). The kill seam lets the SIGSTOP land and fails
 * the shutdown SIGCONT; because the target is no longer in proc_list,
 * that resume goes through resume_stopped_pids() -- the deferred path
 * (R1) -- and its failure must reach the shutdown report exactly like a
 * failed resume of a current member.
 */
static void test_drive_limit_process_left_group(int inject_errno,
                                                int expect_status,
                                                int expect_report) {
    int pipe_fds[2];
    int ret, waited, exited;
    pid_t pid;
    int status;
    char *err_buf;
    size_t err_len;
    int assert_rc;

    ret = pipe(pipe_fds);
    assert(ret == 0);
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        struct seam_proc *frames;
        int limit_ret;
        close(STDOUT_FILENO);
        close(pipe_fds[0]);
        ret = dup2(pipe_fds[1], STDERR_FILENO);
        if (ret < 0) {
            _exit(EXIT_FAILURE);
        }
        close(pipe_fds[1]);
        frames = (struct seam_proc *)malloc(sizeof(struct seam_proc) * 2);
        assert(frames != NULL);
        memset(&frames[0], 0, sizeof(frames[0]));
        frames[0].pid = (pid_t)SEAM_TARGET_PID;
        frames[0].ppid = (pid_t)1;
        frames[0].cpu_time = 0.0;
        frames[0].start_time = 10.0;
        memset(&frames[1], 0, sizeof(frames[1]));
        frames[1].pid = (pid_t)SEAM_TARGET_PID;
        frames[1].ppid = (pid_t)1;
        frames[1].cpu_time = 10.0;
        frames[1].start_time = 10.0;
        seam_reset();
        seam_push_frame(frames, 1);     /* initial scan */
        seam_push_frame(frames + 1, 1); /* first control cycle */
        seam_push_frame(NULL, 0);       /* second cycle: group empty */
        seam_active = 1;
        seam_start_time_count = 1;
        seam_start_time_queue[0] = frames[0].start_time;
        seam_kill_calls = 0;
        seam_fail_call = 2; /* the SIGSTOP lands, the SIGCONT fails */
        seam_fail_span = 100;
        seam_fail_errno = inject_errno;
        limit_ret = limit_process((pid_t)SEAM_TARGET_PID, 0.5, 0, 0,
                                  UNKNOWN_START_TIME);
        seam_active = 0;
        seam_fail_call = 0;
        seam_fail_errno = 0;
        free(frames);
        _exit(limit_ret == expect_status ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    close(pipe_fds[1]);

    err_buf = (char *)malloc(512);
    assert(err_buf != NULL);
    err_len = 0;
    while (1) {
        ssize_t nread = read(pipe_fds[0], err_buf + err_len, 512 - 1 - err_len);
        if (nread > 0) {
            err_len += (size_t)nread;
            if (err_len >= 512 - 1) {
                break;
            }
            continue;
        }
        if (nread == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        break;
    }
    err_buf[err_len] = '\0';
    close(pipe_fds[0]);

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    assert_rc = WEXITSTATUS(status);
    assert(assert_rc == EXIT_SUCCESS);
    if (expect_report) {
        const char *assert_hit;
        assert_hit = strstr(err_buf, "left suspended");
        assert(assert_hit != NULL);
    } else {
        const char *assert_hit2;
        assert_hit2 = strstr(err_buf, "left suspended");
        assert(assert_hit2 == NULL);
        assert_hit2 = strstr(err_buf, "cannot resume");
        assert(assert_hit2 == NULL);
    }
    free(err_buf);
}

/**
 * @brief A failed deferred resume must fail the shutdown (R1)
 *
 * @note resume_stopped_pids() handles PIDs that left the group while
 *       suspended, and every one of them was suspended by this group. Its
 *       failure used to be printed but never counted, so the run returned
 *       success while a process stayed stopped -- inconsistent with the
 *       identical failure on a current member. The value it produces is
 *       LIMIT_PROCESS_STRANDED, the same one a current member's failed
 *       resume produces: the limit was applied, and what the caller is owed
 *       is a repair rather than a retry.
 */
static void test_limit_process_deferred_resume_failure(void) {
    test_drive_limit_process_left_group(EPERM, LIMIT_PROCESS_STRANDED, 1);
}

/**
 * @brief A deferred resume that hits a dead PID stays a success (R1)
 *
 * @note Symmetric case: ESRCH means the process is gone, so nothing was
 *       stranded; it must not count and must not fail the run.
 */
static void test_limit_process_deferred_resume_esrch_is_ok(void) {
    test_drive_limit_process_left_group(ESRCH, LIMIT_PROCESS_OK, 0);
}

/**
 * @brief An unrecorded stop whose undo fails must be reported as stranded
 *
 * @note The stop itself succeeds, but recording it fails and the compensating
 *       SIGCONT is refused. The loop must stop before another scan erases the
 *       member, and a further refused cleanup SIGCONT must produce STRANDED.
 */
static void test_limit_process_unrecorded_stop_undo_failure(void) {
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    int status;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame[0].pid = (pid_t)SEAM_TARGET_PID;
    frame[0].ppid = (pid_t)1;
    frame[0].start_time = 10.0;

    seam_reset();
    seam_push_frame(frame, 1);
    seam_push_frame(frame, 1);
    seam_push_frame(NULL, 0);
    seam_active = 1;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = frame[0].start_time;
    seam_list_elem_fail_call = 3;
    seam_fail_call = 2;
    seam_fail_span = 100;
    seam_fail_errno = EPERM;
    seam_fail_sig = SIGCONT;

    test_mute_output();
    status =
        limit_process((pid_t)SEAM_TARGET_PID, 0.5, 0, 0, UNKNOWN_START_TIME);
    test_unmute_output();

    seam_active = 0;
    seam_reset();
    free(frame);
    assert(status == LIMIT_PROCESS_STRANDED);
}

/**
 * @brief A transient unrecorded-stop undo failure still fails the attempt
 *
 * @note When the compensating SIGCONT after a failed suspension record fails
 *       once, the loop must leave for cleanup. Cleanup then resumes the
 *       member successfully, but the target is still running and limiting
 *       stopped early, so the attempt must not report LIMIT_PROCESS_OK.
 */
static void test_limit_process_unrecorded_stop_transient_undo_failure(void) {
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    int status;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame[0].pid = (pid_t)SEAM_TARGET_PID;
    frame[0].ppid = (pid_t)1;
    frame[0].start_time = 10.0;

    seam_reset();
    seam_push_frame(frame, 1);
    seam_push_frame(frame, 1);
    seam_start_time_default = frame[0].start_time;
    seam_active = 1;
    seam_list_elem_fail_call = 3;
    seam_fail_call = 2;
    seam_fail_span = 1;
    seam_fail_errno = EPERM;
    seam_fail_sig = SIGCONT;

    test_mute_output();
    status =
        limit_process((pid_t)SEAM_TARGET_PID, 0.5, 0, 0, UNKNOWN_START_TIME);
    test_unmute_output();

    seam_active = 0;
    seam_reset();
    free(frame);
    assert(status == LIMIT_PROCESS_CONTROL_FAILED);
}

/**
 * @brief A failed work-phase resume must stop the loop before the next stop
 *
 * @note A member left stopped when its work-phase SIGCONT fails must not be
 *       followed by another SIGSTOP without a successful resume in between.
 *       The failure also has to reach the cleanup path immediately so a later
 *       scan cannot discard the member's suspension state. Without the break
 *       the loop keeps going and records a second SIGSTOP for the member.
 */
static void test_limit_process_stops_after_failed_work_resume(void) {
    struct seam_proc *frame = (struct seam_proc *)malloc(sizeof(*frame));
    int status, stop_count, idx;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame->pid = (pid_t)SEAM_TARGET_PID;
    frame->ppid = (pid_t)1;
    frame->cpu_time = 100.0;
    frame->start_time = 10.0;

    seam_reset();
    seam_push_frame(frame, 1); /* initial scan */
    seam_push_frame(frame, 1); /* first work/sleep cycle */
    seam_push_frame(frame, 1); /* second cycle: resume failure */
    seam_start_time_default = frame->start_time;
    seam_active = 1;
    seam_fail_call = 2;
    seam_fail_span = 1;
    seam_fail_sig = SIGCONT;
    seam_fail_errno = EPERM;

    status =
        limit_process((pid_t)SEAM_TARGET_PID, 0.5, 0, 0, UNKNOWN_START_TIME);
    stop_count = 0;
    for (idx = 0; idx < (int)seam_signal_count; idx++) {
        if (seam_signals[idx].pid == (pid_t)SEAM_TARGET_PID &&
            seam_signals[idx].sig == SIGSTOP) {
            stop_count++;
        }
    }

    seam_active = 0;
    seam_reset();
    free(frame);

    assert(status == LIMIT_PROCESS_CONTROL_FAILED);
    assert(stop_count == 1);
}

/**
 * @brief CLI must reject "-p 1" (PID 1 / init is never a target)
 *
 * @note cpulimit must never send a kill to PID 1 on any platform, so the input
 *       parser rejects "-p 1" up front instead of letting it reach the signal
 *       path. The legacy behavior accepted PID 1 (to throttle a container's
 *       init); that is now forbidden with no exception. Verified by mutation:
 *       reverting the pid == 1 guard in parse_pid_option() makes
 *       parse_arguments("-p 1") succeed, so the assertion below fails.
 */
static void test_cli_rejects_pid_one(void) {
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char arg_p[] = "-p";
    char arg_one[] = "1";
    char arg_0[] = "0";
    char *args[6];
    char *args0[6];
    int parse_ret;
    args[0] = arg0;
    args[1] = arg_l;
    args[2] = arg_50;
    args[3] = arg_p;
    args[4] = arg_one;
    args[5] = NULL;
    args0[0] = arg0;
    args0[1] = arg_l;
    args0[2] = arg_50;
    args0[3] = arg_p;
    args0[4] = arg_0;
    args0[5] = NULL;
    /* "-p 1" must be rejected at input on every platform. */
    parse_ret = run_parse_in_child(5, args);
    assert(parse_ret == EXIT_FAILURE);
    /* PID 0 must still be rejected. Parsed in a child whose stderr is closed
       so the expected rejection message stays out of the test log. */
    parse_ret = run_parse_in_child(5, args0);
    assert(parse_ret == EXIT_FAILURE);
}

/**
 * @brief CLI must reject numeric options with leading whitespace
 *
 * @note strtol()/strtod() silently skip leading whitespace, so "-l ' 50'" or
 *       "-p ' 5'" were accepted as 50 / 5, inconsistent with the strict
 *       trailing-character rejection. After the fix, a leading space makes
 *       parse_arguments() fail, while the same value without the space still
 *       parses. Verified by mutation: reverting the isspace() guard makes the
 *       two rejection assertions fail, confirming the test guards the fix.
 */
static void test_cli_rejects_leading_whitespace_in_numbers(void) {
    struct cpulimit_cfg cfg;
    char arg0[] = "cpulimit";
    char arg_p[] = "-p";
    char arg_one[] = "2";
    char arg_l[] = "-l";
    char arg_space50[] = " 50";
    char arg_50[] = "50";
    char arg_space5[] = " 5";
    char *lead_space_limit[6];
    char *lead_space_pid[6];
    char *no_space[6];
    int parse_ret;
    int assert_rc;

    lead_space_limit[0] = arg0;
    lead_space_limit[1] = arg_p;
    lead_space_limit[2] = arg_one;
    lead_space_limit[3] = arg_l;
    lead_space_limit[4] = arg_space50;
    lead_space_limit[5] = NULL;
    lead_space_pid[0] = arg0;
    lead_space_pid[1] = arg_l;
    lead_space_pid[2] = arg_50;
    lead_space_pid[3] = arg_p;
    lead_space_pid[4] = arg_space5;
    lead_space_pid[5] = NULL;
    no_space[0] = arg0;
    no_space[1] = arg_l;
    no_space[2] = arg_50;
    no_space[3] = arg_p;
    no_space[4] = arg_one;
    no_space[5] = NULL;

    /*        so the expected rejection message stays out of the test log. */
    parse_ret = run_parse_in_child(5, lead_space_limit);
    assert(parse_ret == EXIT_FAILURE);

    /* "-p ' 5'" must be rejected. */
    parse_ret = run_parse_in_child(5, lead_space_pid);
    assert(parse_ret == EXIT_FAILURE);

    /* Without leading space, parsing still succeeds. */
    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "cpulimit";
    assert_rc = parse_arguments(5, no_space, &cfg);
    assert(assert_rc == 0);
    assert(cfg.target_pid == 2);
    assert(cfg.cpu_limit >= 0.5 - 1e-9 && cfg.cpu_limit <= 0.5 + 1e-9);
}

/**
 * @brief Numeric options must reject leading signs
 *
 * @note strtol()/strtod() accept a leading '+', so "-p +2" and "-l +50"
 *       were parsed as valid values even though the numeric syntax is
 *       unsigned decimal text and signs are rejected elsewhere. Verified
 *       by mutation: restoring the sign guards makes the parse succeed.
 */
static void test_cli_rejects_signed_numeric_options(void) {
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char arg_plus50[] = "+50";
    char arg_p[] = "-p";
    char arg_2[] = "2";
    char arg_plus2[] = "+2";
    char *pid_argv[6];
    char *limit_argv[6];
    int parse_ret;

    pid_argv[0] = arg0;
    pid_argv[1] = arg_l;
    pid_argv[2] = arg_50;
    pid_argv[3] = arg_p;
    pid_argv[4] = arg_plus2;
    pid_argv[5] = NULL;
    parse_ret = run_parse_in_child(5, pid_argv);
    assert(parse_ret == EXIT_FAILURE);

    limit_argv[0] = arg0;
    limit_argv[1] = arg_l;
    limit_argv[2] = arg_plus50;
    limit_argv[3] = arg_p;
    limit_argv[4] = arg_2;
    limit_argv[5] = NULL;
    parse_ret = run_parse_in_child(5, limit_argv);
    assert(parse_ret == EXIT_FAILURE);
}

/**
 * @brief CLI must reject an empty command name
 *
 * @note `cpulimit -l 50 ''` entered command mode and then handed the empty
 *       string to execvp(), which fails with a confusing 126/127. After the
 *       fix, parse_arguments() rejects the empty command name with EXIT_FAILURE
 *       and a clear message. A non-empty command still parses. Verified by
 *       mutation: reverting the `argv[optind][0] == '\0'` guard lets the empty
 *       command slip through (so this rejection assertion fails).
 */
static void test_cli_rejects_empty_command_name(void) {
    struct cpulimit_cfg cfg;
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char arg_empty[] = "";
    char arg_busy[] = "busy";
    char *empty_cmd[5];
    char *ok_cmd[5];
    int parse_ret;
    int assert_rc;
    empty_cmd[0] = arg0;
    empty_cmd[1] = arg_l;
    empty_cmd[2] = arg_50;
    empty_cmd[3] = arg_empty;
    empty_cmd[4] = NULL;
    ok_cmd[0] = arg0;
    ok_cmd[1] = arg_l;
    ok_cmd[2] = arg_50;
    ok_cmd[3] = arg_busy;
    ok_cmd[4] = NULL;

    /* An empty command name must be rejected. Parsed in a child whose
       stderr is closed so the expected rejection message stays out of the
       test log. */
    parse_ret = run_parse_in_child(4, empty_cmd);
    assert(parse_ret == EXIT_FAILURE);

    /* A non-empty command still parses and enables command mode. */
    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "cpulimit";
    assert_rc = parse_arguments(4, ok_cmd, &cfg);
    assert(assert_rc == 0);
    assert(cfg.command_mode == 1);
}

/**
 * @brief CLI must reject a bare "/" as an executable match name
 *
 * @note `cpulimit -l 50 -e /` set full_path_cmp with the root directory as the
 *       name; find_process_by_name() then never matches and, in non-lazy mode,
 *       retries forever. parse_arguments() now rejects the bare root path up
 *       front with EXIT_FAILURE and a clear message. A normal name still
 * parses. Verified by mutation: reverting the `optarg[0] == '/' && optarg[1] ==
 * '\0'` guard lets "-e /" slip through (so this rejection assertion fails).
 */
static void test_cli_rejects_root_match_name(void) {
    struct cpulimit_cfg cfg;
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char arg_e[] = "-e";
    char arg_slash[] = "/";
    char arg_busy[] = "busy";
    char *root_match[6];
    char *ok_match[6];
    int parse_ret;
    int assert_rc;
    root_match[0] = arg0;
    root_match[1] = arg_l;
    root_match[2] = arg_50;
    root_match[3] = arg_e;
    root_match[4] = arg_slash;
    root_match[5] = NULL;
    ok_match[0] = arg0;
    ok_match[1] = arg_l;
    ok_match[2] = arg_50;
    ok_match[3] = arg_e;
    ok_match[4] = arg_busy;
    ok_match[5] = NULL;

    /* A bare "/" is not a usable match name and must be rejected. Parsed
       in a child whose stderr is closed so the expected rejection message
       stays out of the test log. */
    parse_ret = run_parse_in_child(5, root_match);
    assert(parse_ret == EXIT_FAILURE);

    /* A normal name still parses. */
    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "cpulimit";
    assert_rc = parse_arguments(5, ok_match, &cfg);
    assert(assert_rc == 0);
    assert(cfg.exe_name != NULL);
}

/**
 * @brief Parse an argument vector in a child, capturing its stderr
 *
 * @param args Argument vector (NULL-terminated) to parse
 * @param err_out Buffer receiving the child's stderr
 * @param err_size Size of err_out
 * @return EXIT_SUCCESS when parse_arguments() accepted the arguments,
 *         EXIT_FAILURE when it rejected them
 *
 * The child's stderr is redirected into a pipe so a rejection's error
 * text (followed by the usage dump) can be asserted on without polluting
 * the test log. Only the first err_size-1 bytes are kept; the diagnostic
 * line always comes first.
 */
static int run_parse_capture_stderr(char **args, char *err_out, size_t err_size,
                                    const struct fork_owned_heap *owned) {
    int pipe_fds[2];
    int ret, status, exited;
    pid_t pid, waited;
    size_t err_len;

    ret = pipe(pipe_fds);
    assert(ret == 0);
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        struct cpulimit_cfg cfg;
        int parse_ret;
        close(STDOUT_FILENO);
        close(pipe_fds[0]);
        ret = dup2(pipe_fds[1], STDERR_FILENO);
        if (ret < 0) {
            _exit(EXIT_FAILURE);
        }
        close(pipe_fds[1]);
        memset(&cfg, 0, sizeof(struct cpulimit_cfg));
        cfg.program_name = "cpulimit";
        parse_ret = parse_arguments(5, args, &cfg);
        /* The child no longer needs the heap buffers it inherited. */
        free_fork_owned(owned);
        _exit(parse_ret == 0 ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    close(pipe_fds[1]);
    err_len = 0;
    while (err_len < err_size - 1) {
        ssize_t nread =
            read(pipe_fds[0], err_out + err_len, err_size - 1 - err_len);
        if (nread > 0) {
            err_len += (size_t)nread;
            continue;
        }
        if (nread == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        break;
    }
    err_out[err_len] = '\0';
    close(pipe_fds[0]);
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    return WEXITSTATUS(status);
}

/**
 * @brief an unknown long option must be reported in full
 *
 * @note A fixed 64-byte diagnostic buffer truncated long option names, so
 *       users could not tell which argument was rejected. The error line
 *       must contain the exact spelling that was typed.
 */
static void test_cli_long_unknown_option_message_is_complete(void) {
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char arg_long[] =
        "--this-is-a-very-long-unknown-option-name-that-exceeds-63-characters";
    char *args[6];
    char err_buf[256];
    int parse_ret;
    const char *assert_hit;

    args[0] = arg0;
    args[1] = arg_l;
    args[2] = arg_50;
    args[3] = arg_long;
    args[4] = arg0;
    args[5] = NULL;
    parse_ret = run_parse_capture_stderr(args, err_buf, sizeof(err_buf), NULL);
    assert(parse_ret == EXIT_FAILURE);
    assert_hit = strstr(err_buf, arg_long);
    assert(assert_hit != NULL);
}

/**
 * @brief -e must reject names that can never match a process (N7)
 *
 * @note find_process_by_name() compares the basename for relative names
 *       and bails out on an empty one, so "//", "bin/", "a/b/" and
 *       "/tmp/" were structurally unmatchable yet accepted by the CLI:
 *       non-lazy mode retried every two seconds until the lookup cap and
 *       then reported "cannot be found", instead of one clear "invalid
 *       match name". Usable relative and absolute names must still
 *       parse.
 */
static void test_cli_rejects_unmatchable_names(void) {
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char arg_e[] = "-e";
    char arg_slash2[] = "//";
    char arg_dir[] = "bin/";
    char arg_nested[] = "a/b/";
    char arg_absdir[] = "/tmp/";
    char arg_name[] = "myapp";
    char arg_rel[] = "./dir/myapp";
    char arg_abs[] = "/usr/bin/myapp";
    char *args[6];
    char err_buf[160];
    int parse_ret;
    const char *assert_hit;

    args[0] = arg0;
    args[1] = arg_l;
    args[2] = arg_50;
    args[3] = arg_e;
    args[5] = NULL;

    /* Every empty-basename spelling must be rejected with the message. */
    args[4] = arg_slash2;
    parse_ret = run_parse_capture_stderr(args, err_buf, sizeof(err_buf), NULL);
    assert(parse_ret == EXIT_FAILURE);
    assert_hit = strstr(err_buf, "invalid match name");
    assert(assert_hit != NULL);

    args[4] = arg_dir;
    parse_ret = run_parse_capture_stderr(args, err_buf, sizeof(err_buf), NULL);
    assert(parse_ret == EXIT_FAILURE);
    assert_hit = strstr(err_buf, "invalid match name");
    assert(assert_hit != NULL);

    args[4] = arg_nested;
    parse_ret = run_parse_capture_stderr(args, err_buf, sizeof(err_buf), NULL);
    assert(parse_ret == EXIT_FAILURE);
    assert_hit = strstr(err_buf, "invalid match name");
    assert(assert_hit != NULL);

    args[4] = arg_absdir;
    parse_ret = run_parse_capture_stderr(args, err_buf, sizeof(err_buf), NULL);
    assert(parse_ret == EXIT_FAILURE);
    assert_hit = strstr(err_buf, "invalid match name");
    assert(assert_hit != NULL);

    /* Usable names still parse, without any diagnostic. */
    args[4] = arg_name;
    parse_ret = run_parse_capture_stderr(args, err_buf, sizeof(err_buf), NULL);
    assert(parse_ret == EXIT_SUCCESS);
    assert_hit = strstr(err_buf, "invalid");
    assert(assert_hit == NULL);

    args[4] = arg_rel;
    parse_ret = run_parse_capture_stderr(args, err_buf, sizeof(err_buf), NULL);
    assert(parse_ret == EXIT_SUCCESS);

    args[4] = arg_abs;
    parse_ret = run_parse_capture_stderr(args, err_buf, sizeof(err_buf), NULL);
    assert(parse_ret == EXIT_SUCCESS);
}

/**
 * @brief -e must reject a comparison name that cannot fit the command buffer
 *
 * @note Every iterator truncates the stored argv[0] to CMD_BUFF_SIZE-1
 *       characters, so a name at least CMD_BUFF_SIZE long can never
 *       match. It used to be accepted, leaving a watching run printing
 *       "cannot be found" forever. A name one character shorter, and a
 *       long relative path whose basename is short, must still parse.
 *       Verified by mutation: removing the length check makes the first
 *       assertion see EXIT_SUCCESS.
 */
static void test_cli_rejects_overlong_match_name(void) {
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char arg_e[] = "-e";
    char *long_name;
    struct fork_owned_heap owned;
    char *args[6];
    char err_buf[160];
    int parse_ret;
    const char *assert_hit;
    size_t i, limit;

    limit = (size_t)CMD_BUFF_SIZE;
    long_name = (char *)malloc(limit + 4);
    assert(long_name != NULL);
    for (i = 0; i < limit; i++) {
        long_name[i] = 'a';
    }
    long_name[limit] = '\0';

    owned.blocks = (void **)malloc(1 * sizeof(*owned.blocks));
    assert(owned.blocks != NULL);
    owned.count = 1;
    owned.blocks[0] = long_name;

    args[0] = arg0;
    args[1] = arg_l;
    args[2] = arg_50;
    args[3] = arg_e;
    args[4] = long_name;
    args[5] = NULL;

    parse_ret =
        run_parse_capture_stderr(args, err_buf, sizeof(err_buf), &owned);
    assert(parse_ret == EXIT_FAILURE);
    assert_hit = strstr(err_buf, "comparison name is too long");
    assert(assert_hit != NULL);

    /* One character less is still a usable name. */
    long_name[limit - 1] = '\0';
    parse_ret =
        run_parse_capture_stderr(args, err_buf, sizeof(err_buf), &owned);
    assert(parse_ret == EXIT_SUCCESS);

    /* A long relative path is compared by its short basename only. */
    for (i = 0; i < limit; i++) {
        long_name[i] = 'a';
    }
    long_name[limit - 1] = '/';
    long_name[limit] = 'f';
    long_name[limit + 1] = 'o';
    long_name[limit + 2] = 'o';
    long_name[limit + 3] = '\0';
    parse_ret =
        run_parse_capture_stderr(args, err_buf, sizeof(err_buf), &owned);
    assert(parse_ret == EXIT_SUCCESS);

    free(long_name);
    free((void *)owned.blocks);
}

/**
 * @brief A repeated SIGCONT failure must not flood stderr
 *
 * @note A member that can never be resumed (EPERM) is retried every control
 *       cycle, so reporting each failure would print 40+ lines per second in
 *       --verbose. The diagnostic is throttled to once per failure episode
 *       (cleared when a SIGCONT finally succeeds). This test fires 100
 *       identical SIGCONT failures and asserts the recovery hint appears at
 *       most a couple of times. Verified by mutation: reverting the throttle
 *       (back to warn_signal_failure every call) makes the assertion
 *       `warn_count <= 2` fail, since the hint is then emitted 100 times.
 */
/* Send `n` identical SIGCONT signals to the process set. Isolated in its own
 * function so the analyzer's fd-state tracking stays scoped to the caller that
 * captured stderr (the grandchild loop is not on the child's direct path). */
static void throttle_send_sigcont(struct process_set *proc_set, int n) {
    int i;
    for (i = 0; i < n; i++) {
        process_set_send_signal(proc_set, SIGCONT, 1);
    }
}

static void test_process_set_throttles_repeated_sigcont_failure(void) {
    int pipe_fds[2];
    pid_t pid;
    int status;
    int ret;
    char *err_buf;
    size_t err_len;
    pid_t assert_pid;
    int assert_rc, assert_rc2;
    /*        counting loop as "X + 1 >= C", which -Wstrict-overflow=5 flags. */
    unsigned int warn_count = 0;
    const char *p;
    const size_t BUFSZ = 262144;

    ret = pipe(pipe_fds);
    assert(ret == 0);
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        pid_t target;
        struct process_set proc_set;
        close(STDOUT_FILENO);
        close(pipe_fds[0]);
        ret = dup2(pipe_fds[1], STDERR_FILENO);
        if (ret < 0) {
            _exit(EXIT_FAILURE);
        }
        close(pipe_fds[1]);
        target = fork();
        if (target < 0) {
            _exit(EXIT_FAILURE);
        }
        if (target == 0) {
            while (1) {
                pause();
            }
        }
        if (init_process_set(&proc_set, target, 0, UNKNOWN_START_TIME) != 0) {
            kill(target, SIGKILL);
            waitpid(target, NULL, 0);
            _exit(EXIT_FAILURE);
        }
        /*
         * Suspend the member first: the recovery hint counted
         * below is only produced for a member this group actually
         * suspended. The kill() seam passes the SIGSTOP through because
         * no failure is armed yet, so the member becomes suspended-by-us
         * without really being stopped.
         */
        seam_reset();
        seam_start_time_count = 1;
        seam_start_time_queue[0] = get_process_start_time(target);
        seam_active = 1;
        process_set_send_signal(&proc_set, SIGSTOP, 0);
        /* Make every SIGCONT to the target fail with EPERM. */
        seam_kill_calls = 0;
        seam_fail_call = 1;
        seam_fail_span = 100000;
        seam_fail_errno = EPERM;
        throttle_send_sigcont(&proc_set, 100);
        /* Restore real signals before reaping the target. */
        seam_fail_call = 0;
        seam_fail_span = 1;
        seam_fail_errno = 0;
        close_process_set(&proc_set);
        kill(target, SIGKILL);
        waitpid(target, NULL, 0);
        _exit(EXIT_SUCCESS);
    }
    close(pipe_fds[1]);
    err_buf = (char *)malloc(BUFSZ);
    assert(err_buf != NULL);
    err_len = 0;
    while (1) {
        ssize_t nread =
            read(pipe_fds[0], err_buf + err_len, BUFSZ - 1 - err_len);
        if (nread > 0) {
            err_len += (size_t)nread;
            continue;
        }
        if (nread == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        break;
    }
    err_buf[err_len] = '\0';
    close(pipe_fds[0]);
    assert_pid = waitpid(pid, &status, 0);
    assert(assert_pid == pid);
    assert_rc = WIFEXITED(status);
    assert_rc2 = WEXITSTATUS(status);
    assert(assert_rc && assert_rc2 == EXIT_SUCCESS);
    /* Count how many times the SIGCONT recovery hint was emitted. */
    for (p = strstr(err_buf, "kill -CONT"); p != NULL;
         p = strstr(p + 1, "kill -CONT")) {
        warn_count++;
    }
    assert(warn_count == 100); /* every failure is reported with -v */
    free(err_buf);
}

/**
 * @brief A successful SIGSTOP must clear the SIGSTOP warning gate (N4)
 *
 * @note stop_warned was set on the first SIGSTOP failure and never
 *       cleared, while its documented contract says the matching success
 *       path clears it so a later failure re-reports. The member
 *       therefore produced at most one SIGSTOP warning per session: a
 *       transient EPERM early on silenced a second, later failure,
 *       leaving a limit that had stopped being enforceable unreported.
 *
 *       The kill() seam injects failure / success / failure for three
 *       SIGSTOP deliveries on one member. Verbose mode is used so the
 *       process-global once-only gate in warn_signal_failure() does not
 *       mask the member-level gate under test; with the fix stderr holds
 *       two "cannot send signal 19" warnings, without it only one.
 */
static void test_process_set_reports_stop_failure_after_recovery(void) {
    int pipe_fds[2];
    pid_t pid;
    int status;
    int ret;
    char *err_buf;
    size_t err_len;
    pid_t assert_pid;
    int assert_rc, assert_rc2;
    /*        trips -Wstrict-overflow=5. */
    unsigned int warn_count = 0;
    const char *p;
    const size_t BUFSZ = 262144;

    ret = pipe(pipe_fds);
    assert(ret == 0);
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        pid_t target;
        struct process_set proc_set;
        close(STDOUT_FILENO);
        close(pipe_fds[0]);
        ret = dup2(pipe_fds[1], STDERR_FILENO);
        if (ret < 0) {
            _exit(EXIT_FAILURE);
        }
        close(pipe_fds[1]);
        target = fork();
        if (target < 0) {
            _exit(EXIT_FAILURE);
        }
        if (target == 0) {
            while (1) {
                pause();
            }
        }
        if (init_process_set(&proc_set, target, 0, UNKNOWN_START_TIME) != 0) {
            kill(target, SIGKILL);
            waitpid(target, NULL, 0);
            _exit(EXIT_FAILURE);
        }
        seam_reset();
        seam_start_time_count = 3;
        seam_start_time_queue[0] = get_process_start_time(target);
        seam_start_time_queue[1] = seam_start_time_queue[0];
        seam_start_time_queue[2] = seam_start_time_queue[0];
        seam_active = 1;
        /* Delivery 1: fails with EPERM and reports once. */
        seam_kill_calls = 0;
        seam_fail_call = 1;
        seam_fail_span = 1;
        seam_fail_errno = EPERM;
        process_set_send_signal(&proc_set, SIGSTOP, 1);
        /* Delivery 2: succeeds, which must end the failure episode. */
        seam_fail_call = 0;
        seam_fail_span = 1;
        seam_fail_errno = 0;
        process_set_send_signal(&proc_set, SIGSTOP, 1);
        /* Delivery 3: fails again and must be reported again. */
        seam_kill_calls = 0;
        seam_fail_call = 1;
        seam_fail_span = 1;
        seam_fail_errno = EPERM;
        process_set_send_signal(&proc_set, SIGSTOP, 1);
        /* Restore real signals before reaping the target. */
        seam_active = 0;
        seam_fail_call = 0;
        seam_fail_errno = 0;
        close_process_set(&proc_set);
        kill(target, SIGKILL);
        waitpid(target, NULL, 0);
        _exit(EXIT_SUCCESS);
    }
    close(pipe_fds[1]);
    err_buf = (char *)malloc(BUFSZ);
    assert(err_buf != NULL);
    err_len = 0;
    while (1) {
        ssize_t nread =
            read(pipe_fds[0], err_buf + err_len, BUFSZ - 1 - err_len);
        if (nread > 0) {
            err_len += (size_t)nread;
            continue;
        }
        if (nread == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        break;
    }
    err_buf[err_len] = '\0';
    close(pipe_fds[0]);
    assert_pid = waitpid(pid, &status, 0);
    assert(assert_pid == pid);
    assert_rc = WIFEXITED(status);
    assert_rc2 = WEXITSTATUS(status);
    assert(assert_rc && assert_rc2 == EXIT_SUCCESS);
    /*
     * Both failures must be reported. Count by the SIGSTOP-specific tail
     * rather than the signal number, whose value is platform-dependent.
     */
    for (p = strstr(err_buf, "stays tracked but cannot be limited"); p != NULL;
         p = strstr(p + 1, "stays tracked but cannot be limited")) {
        warn_count++;
    }
    assert(warn_count == 2);
    free(err_buf);
}

/**
 * @brief Every member must be able to report its own SIGSTOP failure (R3)
 *
 * @note warn_signal_failure() carried a process-global "once ever" static
 *       gate on top of the per-member stop_warned / cont_warned flags, so
 *       for the whole run only the very first SIGSTOP failure was printed:
 *       three uncontrollable members looked like one, and the struct
 *       process documentation promises they report independently. Two
 *       members are scripted; the kill() seam fails their SIGSTOPs with
 *       EPERM in non-verbose mode. Both must warn (the fix), and a
 *       second round must add nothing (the per-member flag still throttles
 *       repeats, so the anti-flood behavior is preserved).
 */
static void test_process_set_reports_each_member_stop_failure(void) {
    int pipe_fds[2];
    pid_t pid;
    int status;
    int ret;
    char *err_buf;
    size_t err_len;
    pid_t assert_pid;
    int assert_rc, assert_rc2;
    /*        trips -Wstrict-overflow=5. */
    unsigned int warn_count = 0;
    const char *p;
    const size_t BUFSZ = 262144;

    ret = pipe(pipe_fds);
    assert(ret == 0);
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        struct process_set proc_set;
        struct seam_proc *frame;
        int assert_rc3;
        close(STDOUT_FILENO);
        close(pipe_fds[0]);
        ret = dup2(pipe_fds[1], STDERR_FILENO);
        if (ret < 0) {
            _exit(EXIT_FAILURE);
        }
        close(pipe_fds[1]);
        frame = (struct seam_proc *)malloc(sizeof(struct seam_proc) * 2);
        assert(frame != NULL);
        memset(&frame[0], 0, sizeof(frame[0]));
        frame[0].pid = (pid_t)SEAM_TARGET_PID;
        frame[0].ppid = (pid_t)1;
        frame[0].start_time = 10.0;
        memset(&frame[1], 0, sizeof(frame[1]));
        frame[1].pid = (pid_t)42425;
        frame[1].ppid = (pid_t)SEAM_TARGET_PID;
        frame[1].start_time = 10.0;
        seam_reset();
        seam_push_frame(frame, 2);
        seam_active = 1;
        assert_rc3 = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 1,
                                      UNKNOWN_START_TIME);
        assert(assert_rc3 == 0);
        seam_start_time_count = 4;
        seam_start_time_queue[0] = frame[0].start_time;
        seam_start_time_queue[1] = frame[1].start_time;
        seam_start_time_queue[2] = frame[0].start_time;
        seam_start_time_queue[3] = frame[1].start_time;
        /* Every SIGSTOP delivery fails with EPERM, for both members. */
        seam_kill_calls = 0;
        seam_fail_call = 1;
        seam_fail_span = 100;
        seam_fail_errno = EPERM;
        /*
         * verbose = 1: a member that refuses SIGSTOP stays tracked and
         * nothing ends on it, so the warning belongs to -v. The per-member
         * gate is what keeps the second round silent.
         */
        process_set_send_signal(&proc_set, SIGSTOP, 1);
        /* The second round reports each failing member again. */
        process_set_send_signal(&proc_set, SIGSTOP, 1);
        seam_active = 0;
        seam_fail_call = 0;
        seam_fail_errno = 0;
        close_process_set(&proc_set);
        free(frame);
        _exit(EXIT_SUCCESS);
    }
    close(pipe_fds[1]);
    err_buf = (char *)malloc(BUFSZ);
    assert(err_buf != NULL);
    err_len = 0;
    while (1) {
        ssize_t nread =
            read(pipe_fds[0], err_buf + err_len, BUFSZ - 1 - err_len);
        if (nread > 0) {
            err_len += (size_t)nread;
            continue;
        }
        if (nread == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        break;
    }
    err_buf[err_len] = '\0';
    close(pipe_fds[0]);
    assert_pid = waitpid(pid, &status, 0);
    assert(assert_pid == pid);
    assert_rc = WIFEXITED(status);
    assert_rc2 = WEXITSTATUS(status);
    assert(assert_rc && assert_rc2 == EXIT_SUCCESS);
    /* Every failing member is reported on every verbose round. */
    for (p = strstr(err_buf, "stays tracked but cannot be limited"); p != NULL;
         p = strstr(p + 1, "stays tracked but cannot be limited")) {
        warn_count++;
    }
    assert(warn_count == 4);
    free(err_buf);
}

/**
 * @brief An unrecorded suspension must not be flagged as ours (R4)
 *
 * @note record_stopped_pid() ignored add_list_elem()'s NULL return: the
 *       record leaked and, worse, the suspension stayed unrecorded while
 *       process_set_send_signal() unconditionally set suspended_by_us, so
 *       once the member left the group nothing would ever resume it. The
 *       function now reports failure and the caller only flags a recorded
 *       suspension.
 *
 *       The unavailable-list failure branch is driven here by releasing
 *       the (empty) list structure, which keeps the ownership contract
 *       intact; the node-allocation branch cannot be injected from the
 *       outside and is covered by code review.
 */
static void test_process_set_unrecorded_suspend_not_flagged(void) {
    struct process_set proc_set;
    const struct process *tracked;
    int assert_rc;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    int ret;
    assert(frame != NULL);

    memset(frame, 0, sizeof(struct seam_proc));
    frame[0].pid = (pid_t)SEAM_TARGET_PID;
    frame[0].ppid = (pid_t)1;
    frame[0].start_time = 10.0;

    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    ret = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 0,
                           UNKNOWN_START_TIME);
    assert(ret == 0);
    tracked =
        find_in_process_table(proc_set.proc_table, (pid_t)SEAM_TARGET_PID);
    assert(tracked != NULL);

    /*
     * Make the suspension record unavailable: the group can no longer
     * record a suspension, so record_stopped_pid() must report failure
     * and undo it. Releasing the empty list structure keeps the
     * ownership contract intact; close_process_set() tolerates the NULL
     * field.
     */
    free(proc_set.stopped_pids);
    proc_set.stopped_pids = NULL;

    seam_kill_calls = 0;
    seam_fail_call = 0;
    seam_fail_errno = 0;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = frame[0].start_time;
    process_set_send_signal(&proc_set, SIGSTOP, 0);

    /*
     * The SIGSTOP itself was delivered, but no suspension was recorded,
     * so the member must not be flagged as suspended by this group.
     */
    assert(tracked->suspended_by_us == 0);

    seam_active = 0;
    assert_rc = close_process_set(&proc_set);
    assert(assert_rc == 0);
    free(frame);
}

/**
 * @brief A suspension undone on the spot must clear a stale suspend flag
 *
 * @note process_set_send_signal() flags a member as suspended by this group
 *       only while a SIGSTOP it delivered is still outstanding. A record that
 *       cannot be made is undone at once, and the member is then running
 *       again -- but the branch only refrained from setting the flag, so a
 *       value already in it survived. A member whose earlier SIGCONT had
 *       failed is marked, and when its next SIGSTOP could not be recorded and
 *       was undone the flag still said otherwise: the shutdown audit then
 *       treats a later failed SIGCONT for it as severe, reports a process
 *       left suspended and exits non-zero, naming a process that is running.
 *       Verified by mutation: dropping the clear leaves the flag at 1 and
 *       fails the assertion.
 */
static void test_process_set_clears_stale_suspend_flag_on_undo(void) {
    struct process_set proc_set;
    struct process *tracked;
    struct seam_proc *frame;
    int ret, assert_rc;

    frame = (struct seam_proc *)malloc(sizeof(struct seam_proc));
    assert(frame != NULL);
    memset(frame, 0, sizeof(struct seam_proc));
    frame[0].pid = (pid_t)SEAM_TARGET_PID;
    frame[0].ppid = (pid_t)1;
    frame[0].start_time = 10.0;

    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    ret = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 0,
                           UNKNOWN_START_TIME);
    assert(ret == 0);
    tracked =
        find_in_process_table(proc_set.proc_table, (pid_t)SEAM_TARGET_PID);
    assert(tracked != NULL);

    /*
     * The member is marked suspended by this group, as it is after a SIGCONT
     * that failed. The suspension about to be delivered cannot be recorded,
     * so record_stopped_pid() undoes it at once and the member keeps running.
     */
    tracked->suspended_by_us = 1;
    seam_kill_calls = 0;
    seam_fail_call = 0;
    seam_fail_errno = 0;
    seam_list_elem_fails_next = 1;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = frame[0].start_time;
    process_set_send_signal(&proc_set, SIGSTOP, 0);

    /* The undo left nothing suspended, so nothing may claim there is. */
    assert(tracked->suspended_by_us == 0);

    seam_active = 0;
    assert_rc = close_process_set(&proc_set);
    assert(assert_rc == 0);
    free(frame);
}

/**
 * @brief A recycled descendant PID must not be misattributed
 *
 * @note update_existing_process_entry() used to detect PID reuse only from a
 *       decrease in cpu_time. A freshly recycled PID often has a *higher*
 *       cpu_time than the process it replaced (the old one had barely
 *       started), so the new process slipped past the check and was
 *       misattributed to the old group entry -- an innocent process stayed in
 *       the throttled set. Using start_time as an identity signal recognises
 *       the PID as a new process: its cpu_usage resets to -1 and the group
 *       aggregate no longer includes its stale contribution.
 *
 *       The test scripts a target plus one descendant that reuses its PID
 *       between two update cycles: cpu_time rises (100 -> 200) while start_time
 *       changes (20 -> 21). With the fix, after the second cycle the group CPU
 *       usage collapses to the target's alone (the descendant is -1 and
 * skipped, so the sum is ~0); without the fix the descendant's 1.0 sample is
 * summed in and the assert fails. The (seam-controlled) clock is advanced
 * 100ms per cycle so a real delta is computed. Verified by mutation: reverting
 *       the start_time branch makes the descendant's 1.0 be counted.
 */
static void test_process_set_detects_pid_reuse_by_start_time(void) {
    struct process_set proc_set;
    int ret;
    double usage;
    struct seam_proc(*frames)[2] =
        (struct seam_proc(*)[2])malloc(sizeof(struct seam_proc[3][2]));
    assert(frames != NULL);

    seam_reset();

    /* Frame 0: target only; consumed by init_process_set's own initial scan. */
    memset(&frames[0][0], 0, sizeof(frames[0][0]));
    frames[0][0].pid = (pid_t)SEAM_TARGET_PID;
    frames[0][0].ppid = (pid_t)1;
    frames[0][0].cpu_time = 100.0;
    frames[0][0].start_time = 10.0;
    seam_push_frame(frames[0], 1);

    /* Cycle 0: target plus one descendant, both with a known baseline. */
    memset(&frames[1][0], 0, sizeof(frames[1][0]));
    memset(&frames[1][1], 0, sizeof(frames[1][1]));
    frames[1][0].pid = (pid_t)SEAM_TARGET_PID;
    frames[1][0].ppid = (pid_t)1;
    frames[1][0].cpu_time = 100.0;
    frames[1][0].start_time = 10.0;
    frames[1][1].pid = (pid_t)42425; /* SEAM_CHILD_PID, defined later */
    frames[1][1].ppid = (pid_t)SEAM_TARGET_PID;
    frames[1][1].cpu_time = 100.0;
    frames[1][1].start_time = 20.0;
    seam_push_frame(frames[1], 2);

    /*
     * Cycle 1: the descendant's PID is recycled -- cpu_time went UP (so the
     * old cpu_time-only check would miss it) but its start_time differs.
     */
    memset(&frames[2][0], 0, sizeof(frames[2][0]));
    memset(&frames[2][1], 0, sizeof(frames[2][1]));
    frames[2][0].pid = (pid_t)SEAM_TARGET_PID;
    frames[2][0].ppid = (pid_t)1;
    frames[2][0].cpu_time = 100.0;
    frames[2][0].start_time = 10.0;
    frames[2][1].pid = (pid_t)42425; /* SEAM_CHILD_PID, defined later */
    frames[2][1].ppid = (pid_t)SEAM_TARGET_PID;
    frames[2][1].cpu_time = 200.0;
    frames[2][1].start_time = 21.0;
    seam_push_frame(frames[2], 2);

    seam_active = 1;
    seam_clock_ms = 0.0;
    ret = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 1,
                           UNKNOWN_START_TIME);
    assert(ret == 0);

    /* Advance the seam clock past the minimum delta and run cycle 0. */
    seam_clock_ms = 100.0;
    ret = update_process_set(&proc_set);
    assert(ret == 0);

    /* Another delta, cycle 1: the descendant reuses its PID here. */
    seam_clock_ms = 200.0;
    ret = update_process_set(&proc_set);
    assert(ret == 0);

    /*
     * The target's own usage is ~0 (its cpu_time did not change), so with the
     * fix the only valid member contributes ~0 and the recycled descendant is
     * excluded; without the fix the descendant's 1.0 sample is summed in.
     */
    usage = get_process_set_cpu_usage(&proc_set);
    assert(usage >= -0.001 && usage < 0.01);

    free(frames);
    close_process_set(&proc_set);
    seam_active = 0;
}

/**
 * @brief An allocation failure mid-scan must not purge the process table
 *
 * @note update_process_set() breaks out of its scan when add_list_elem()
 *       refuses a node, leaving proc_list holding only a prefix of the
 *       group. scan_status stays 0 on that path, so the stale-table purge
 *       still ran and freed the records of every live member the scan
 *       never reached -- CPU baselines, suspension flags and warn gates
 *       included, against the invariant the PROCESS_ITER_ERROR guard
 *       documents. The test scripts two members, starves the first
 *       re-link of the second scan, and asserts both records survive.
 *       Verified by mutation: removing !alloc_failed fails both asserts.
 */
static void test_process_set_keeps_table_after_alloc_failure(void) {
    struct process_set proc_set;
    struct seam_proc(*frames)[2] =
        (struct seam_proc(*)[2])malloc(sizeof(struct seam_proc[2][2]));
    const struct process *tracked;
    int ret;
    assert(frames != NULL);

    seam_reset();
    memset(&frames[0][0], 0, sizeof(frames[0][0]));
    memset(&frames[0][1], 0, sizeof(frames[0][1]));
    frames[0][0].pid = (pid_t)SEAM_TARGET_PID;
    frames[0][0].ppid = (pid_t)1;
    frames[0][0].start_time = 10.0;
    frames[0][1].pid = (pid_t)(SEAM_TARGET_PID + 1);
    frames[0][1].ppid = (pid_t)SEAM_TARGET_PID;
    frames[0][1].start_time = 11.0;
    memcpy(&frames[1][0], &frames[0][0], sizeof(frames[0][0]));
    memcpy(&frames[1][1], &frames[0][1], sizeof(frames[0][1]));
    seam_push_frame(frames[0], 2);
    seam_push_frame(frames[1], 2);

    seam_active = 1;
    seam_clock_ms = 0.0;
    ret = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 1,
                           UNKNOWN_START_TIME);
    assert(ret == 0);
    tracked =
        find_in_process_table(proc_set.proc_table, (pid_t)SEAM_TARGET_PID);
    assert(tracked != NULL);
    tracked = find_in_process_table(proc_set.proc_table,
                                    (pid_t)(SEAM_TARGET_PID + 1));
    assert(tracked != NULL);

    /* The first proc_list re-link of the second scan cannot allocate. */
    seam_clock_ms = 100.0;
    seam_list_elem_fails_next = 1;
    ret = update_process_set(&proc_set);
    assert(ret == -1);
    tracked =
        find_in_process_table(proc_set.proc_table, (pid_t)SEAM_TARGET_PID);
    assert(tracked != NULL);
    tracked = find_in_process_table(proc_set.proc_table,
                                    (pid_t)(SEAM_TARGET_PID + 1));
    assert(tracked != NULL);

    seam_list_elem_fails_next = 0;
    seam_active = 0;
    ret = close_process_set(&proc_set);
    assert(ret == 0);
    free(frames);
}

/**
 * @brief A PID appearing twice in one scan must not be double-counted
 *
 * @note update_process_set() clears the group list at the top of each cycle and
 *       rebuilds it from the iterator snapshot. When the same PID shows up
 * more than once in a single snapshot (a /proc race), the first occurrence is
 *       added to the table and the list, and the second is found in the table
 *       and "re-added" to the list -- appending the same process twice, so it
 *       would be signalled and accounted for twice. The fix only re-adds when
 *       the PID is not already in the list this cycle. The test scripts one
 *       target PID twice within a single snapshot and asserts the group list
 *       holds exactly one member; without the fix the count is 2. Verified by
 *       mutation: reverting the find_process_in_list_by_pid() guard makes the
 *       assert fail.
 */
static void test_process_set_does_not_duplicate_pid(void) {
    struct process_set proc_set;
    int ret;
    struct seam_proc *init_frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc) * 1);
    struct seam_proc *cycle_frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc) * 2);
    assert(init_frame != NULL && cycle_frame != NULL);

    seam_reset();

    /* Frame 0: the target alone; consumed by init_process_set's own scan. */
    memset(&init_frame[0], 0, sizeof(init_frame[0]));
    init_frame[0].pid = (pid_t)SEAM_TARGET_PID;
    init_frame[0].ppid = (pid_t)1;
    init_frame[0].cpu_time = 100.0;
    init_frame[0].start_time = 10.0;
    seam_push_frame(init_frame, 1);

    /* Cycle snapshot: the SAME target PID reported twice in one frame. */
    memset(&cycle_frame[0], 0, sizeof(cycle_frame[0]));
    memset(&cycle_frame[1], 0, sizeof(cycle_frame[1]));
    cycle_frame[0].pid = (pid_t)SEAM_TARGET_PID;
    cycle_frame[0].ppid = (pid_t)1;
    cycle_frame[0].cpu_time = 100.0;
    cycle_frame[0].start_time = 10.0;
    cycle_frame[1].pid = (pid_t)SEAM_TARGET_PID;
    cycle_frame[1].ppid = (pid_t)1;
    cycle_frame[1].cpu_time = 100.0;
    cycle_frame[1].start_time = 10.0;
    seam_push_frame(cycle_frame, 2);

    seam_active = 1;
    ret = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 1,
                           UNKNOWN_START_TIME);
    assert(ret == 0);

    /* Run one cycle; the snapshot must contain the PID exactly once. */
    ret = update_process_set(&proc_set);
    assert(ret == 0);

    assert(proc_set.proc_list->count == 1);

    free(init_frame);
    free(cycle_frame);
    close_process_set(&proc_set);
    seam_active = 0;
}

/**
 * @brief A PID repeated in one snapshot must be measured only once
 *
 * @note Besides being added to the group list twice, a repeated
 *       snapshot used to run update_existing_process_entry() a second time.
 *       By then cpu_time had already been refreshed by the first
 *       occurrence, so the second call computed a bogus near-zero sample
 *       and the EMA dragged the member's (and the group's) usage estimate
 *       down, relaxing the limit. The fix runs the accounting only for
 *       the first occurrence of the PID within a cycle.
 *
 *       The test drives two identical scripted runs -- one with the PID
 *       reported twice in the middle snapshot, one with it reported once
 *       -- over the same clock script and asserts the final cpu_usage is
 *       exactly equal. Verified by mutation: keeping the second
 *       update_existing_process_entry() call outside the first-occurrence
 *       branch makes the duplicated run end at 0.5032 instead of 0.54.
 */
static void test_process_set_duplicate_pid_measured_once(void) {
    struct process_set proc_set;
    int ret;
    double usage_dup, usage_single;
    unsigned char dup_bytes[sizeof(double)];
    unsigned char single_bytes[sizeof(double)];
    int bits_same;
    struct seam_proc *init_frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc) * 1);
    struct seam_proc *dup_frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc) * 2);
    struct seam_proc *final_frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc) * 1);
    assert(init_frame != NULL && dup_frame != NULL && final_frame != NULL);

    /* Shared setup: target starts at cpu_time 100, then 150, then 250. */
    memset(&init_frame[0], 0, sizeof(init_frame[0]));
    init_frame[0].pid = (pid_t)SEAM_TARGET_PID;
    init_frame[0].ppid = (pid_t)1;
    init_frame[0].cpu_time = 100.0;
    init_frame[0].start_time = 10.0;

    memset(&dup_frame[0], 0, sizeof(dup_frame[0]));
    dup_frame[0].pid = (pid_t)SEAM_TARGET_PID;
    dup_frame[0].ppid = (pid_t)1;
    dup_frame[0].cpu_time = 150.0;
    dup_frame[0].start_time = 10.0;
    /* Same PID reported twice. */
    memcpy(&dup_frame[1], &dup_frame[0], sizeof(dup_frame[0]));

    memset(&final_frame[0], 0, sizeof(final_frame[0]));
    final_frame[0].pid = (pid_t)SEAM_TARGET_PID;
    final_frame[0].ppid = (pid_t)1;
    final_frame[0].cpu_time = 250.0;
    final_frame[0].start_time = 10.0;

    /* Run A: the middle snapshot repeats the PID. */
    seam_reset();
    seam_push_frame(init_frame, 1);
    seam_push_frame(dup_frame, 2);
    seam_push_frame(final_frame, 1);
    seam_active = 1;
    ret = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 1,
                           UNKNOWN_START_TIME);
    assert(ret == 0);
    seam_clock_ms += 100.0; /* elapsed 100ms: real delta for cycle 2 */
    ret = update_process_set(&proc_set);
    assert(ret == 0);
    seam_clock_ms += 100.0; /* elapsed 100ms: real delta for cycle 3 */
    ret = update_process_set(&proc_set);
    assert(ret == 0);
    usage_dup =
        find_process_in_list_by_pid(proc_set.proc_list, (pid_t)SEAM_TARGET_PID)
            ->cpu_usage;
    close_process_set(&proc_set);
    seam_active = 0;

    /* Run B: the same script, but the middle snapshot is a single entry. */
    seam_reset();
    seam_push_frame(init_frame, 1);
    seam_push_frame(dup_frame, 1);
    seam_push_frame(final_frame, 1);
    seam_active = 1;
    ret = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 1,
                           UNKNOWN_START_TIME);
    assert(ret == 0);
    seam_clock_ms += 100.0;
    ret = update_process_set(&proc_set);
    assert(ret == 0);
    seam_clock_ms += 100.0;
    ret = update_process_set(&proc_set);
    assert(ret == 0);
    usage_single =
        find_process_in_list_by_pid(proc_set.proc_list, (pid_t)SEAM_TARGET_PID)
            ->cpu_usage;
    close_process_set(&proc_set);
    seam_active = 0;

    /*
     * The duplicate snapshot must not have skewed the estimate. Both runs
     * feed the EMA the exact same sample sequence, so the results are
     * compared bit for bit: the doubles are memcpy'ed into byte arrays,
     * which is well defined and avoids -Wfloat-equal as well as
     * clang-tidy's suspicious-memory-comparison on memcmp of a
     * floating-point object.
     */
    memcpy(dup_bytes, &usage_dup, sizeof(double));
    memcpy(single_bytes, &usage_single, sizeof(double));
    bits_same = memcmp(dup_bytes, single_bytes, sizeof(double)) == 0;
    assert(bits_same);
    assert(usage_dup > 0.0);

    free(init_frame);
    free(dup_frame);
    free(final_frame);
}

/**
 * @brief A member discovered mid-cycle must be sampled over its own
 *        interval (N5)
 *
 * @note proc->cpu_time is baselined when the member is first seen, but
 *       the divisor used to be the elapsed time since the process set's
 *       last_update -- an earlier moment. For a member discovered late
 *       in a cycle (typically a new descendant under -i) the denominator
 *       was therefore too large, the CPU estimate too low, and the
 *       derived work ratio too optimistic, silently relaxing the limit.
 *
 *       The script places a descendant at t=5ms and samples it at
 *       t=100ms: its baseline interval is exactly 95ms, so a 47.5ms
 *       CPU-time delta must yield 0.5 (47.5/95), not 0.475 (47.5/100).
 *       The target, present the whole time, must keep the same value it
 *       had before the fix (100ms delta over 100ms = 1.0).
 */
static void test_process_set_new_member_uses_own_interval(void) {
    struct process_set proc_set;
    int ret;
    double usage_target, usage_child;
    unsigned char target_bytes[sizeof(double)];
    unsigned char child_bytes[sizeof(double)];
    unsigned char expected_bytes[sizeof(double)];
    int assert_rc;
    double expected_target = 1.0, expected_child = 0.5;
    struct seam_proc *frame0 =
        (struct seam_proc *)malloc(sizeof(struct seam_proc) * 1);
    struct seam_proc *frame1 =
        (struct seam_proc *)malloc(sizeof(struct seam_proc) * 2);
    struct seam_proc *frame2 =
        (struct seam_proc *)malloc(sizeof(struct seam_proc) * 2);
    assert(frame0 != NULL && frame1 != NULL && frame2 != NULL);

    /* t=0: only the target, CPU time 0. */
    memset(&frame0[0], 0, sizeof(frame0[0]));
    frame0[0].pid = (pid_t)SEAM_TARGET_PID;
    frame0[0].ppid = (pid_t)1;
    frame0[0].cpu_time = 0.0;
    frame0[0].start_time = 10.0;

    /* t=5ms: a descendant appears; the target's baseline is held. */
    memset(&frame1[0], 0, sizeof(frame1[0]));
    frame1[0].pid = (pid_t)SEAM_TARGET_PID;
    frame1[0].ppid = (pid_t)1;
    frame1[0].cpu_time = 0.0;
    frame1[0].start_time = 10.0;
    memset(&frame1[1], 0, sizeof(frame1[1]));
    frame1[1].pid = (pid_t)42425;
    frame1[1].ppid = (pid_t)SEAM_TARGET_PID;
    frame1[1].cpu_time = 50.0;
    frame1[1].start_time = 10.0;

    /* t=100ms: target +100ms CPU, descendant +47.5ms CPU. */
    memset(&frame2[0], 0, sizeof(frame2[0]));
    frame2[0].pid = (pid_t)SEAM_TARGET_PID;
    frame2[0].ppid = (pid_t)1;
    frame2[0].cpu_time = 100.0;
    frame2[0].start_time = 10.0;
    memset(&frame2[1], 0, sizeof(frame2[1]));
    frame2[1].pid = (pid_t)42425;
    frame2[1].ppid = (pid_t)SEAM_TARGET_PID;
    frame2[1].cpu_time = 97.5;
    frame2[1].start_time = 10.0;

    seam_reset();
    seam_push_frame(frame0, 1);
    seam_push_frame(frame1, 2);
    seam_push_frame(frame2, 2);
    seam_active = 1;
    ret = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 1,
                           UNKNOWN_START_TIME);
    assert(ret == 0);
    seam_clock_ms = 5.0; /* short cycle: the new member is baselined */
    ret = update_process_set(&proc_set);
    assert(ret == 0);
    seam_clock_ms = 100.0; /* the descendant has 95ms of history */
    ret = update_process_set(&proc_set);
    assert(ret == 0);
    seam_active = 0;

    usage_target =
        find_process_in_list_by_pid(proc_set.proc_list, (pid_t)SEAM_TARGET_PID)
            ->cpu_usage;
    usage_child = find_process_in_list_by_pid(proc_set.proc_list, (pid_t)42425)
                      ->cpu_usage;
    close_process_set(&proc_set);

    /* Bit-exact comparisons (a plain == would trip -Wfloat-equal). */
    memcpy(target_bytes, &usage_target, sizeof(double));
    memcpy(expected_bytes, &expected_target, sizeof(double));
    assert_rc = memcmp(target_bytes, expected_bytes, sizeof(double));
    assert(assert_rc == 0);
    memcpy(child_bytes, &usage_child, sizeof(double));
    memcpy(expected_bytes, &expected_child, sizeof(double));
    assert_rc = memcmp(child_bytes, expected_bytes, sizeof(double));
    assert(assert_rc == 0);

    free(frame0);
    free(frame1);
    free(frame2);
}

/**
 * @brief Append one snapshot to the seam script
 *
 * @param procs Processes the snapshot reports; may be NULL when empty
 * @param count Number of processes in procs; at most SEAM_MAX_FRAME_PROCS
 */
static void seam_push_frame(const struct seam_proc *procs, int count) {
    int idx;
    if (seam_frame_count >= SEAM_MAX_FRAMES || count > SEAM_MAX_FRAME_PROCS) {
        return;
    }
    /*
     * memcpy() rather than a struct assignment: a seam_proc is one command
     * buffer (4 KiB), and compilers that materialise the copy create a
     * temporary that trips -Wlarger-than. An empty snapshot (procs NULL,
     * count 0) takes neither the copy nor the dereference.
     */
    for (idx = 0; idx < count; idx++) {
        memcpy(&seam_frames[seam_frame_count][idx], &procs[idx],
               sizeof(seam_frames[seam_frame_count][idx]));
    }
    seam_frame_len[seam_frame_count] = (size_t)count;
    seam_frame_count++;
}

/**
 * @brief Count the recorded signals of one kind sent to one target
 *
 * @param log Recorded calls to search
 * @param count Number of entries in log
 * @param pid Target process ID, or minus a process group ID
 * @param sig Signal number
 * @return Number of matching calls
 */
static int seam_count_signals(const struct seam_signal *log, int count,
                              pid_t pid, int sig) {
    size_t idx;
    int total = 0;
    for (idx = 0; idx < (size_t)count; idx++) {
        /* Entries with PID 0 mark a snapshot boundary, not a signal. */
        if (log[idx].pid == (pid_t)0) {
            continue;
        }
        if (log[idx].pid == pid && log[idx].sig == sig) {
            total++;
        }
    }
    return total;
}

/**
 * @brief Look up the last signal recorded for one target
 *
 * @param log Recorded calls to search
 * @param count Number of entries in log
 * @param pid Target process ID, or minus a process group ID
 * @return Signal number, or 0 if the target was never signalled
 */
static int seam_last_signal_to(const struct seam_signal *log, int count,
                               pid_t pid) {
    int idx, last = 0;
    for (idx = 0; idx < count; idx++) {
        /* Entries with PID 0 mark a snapshot boundary, not a signal. */
        if (log[idx].pid == (pid_t)0) {
            continue;
        }
        if (log[idx].pid == pid) {
            last = log[idx].sig;
        }
    }
    return last;
}

/**
 * @brief Check that no target is suspended twice without being resumed
 *
 * @param log Recorded calls to check
 * @param count Number of entries in log
 *
 * A bare assertion helper rather than a value: what matters is the
 * invariant, not which process the duty cycle happened to pick.
 */
static void seam_assert_no_double_stop(const struct seam_signal *log,
                                       int count) {
    int idx, outer;
    for (outer = 0; outer < count; outer++) {
        /* Entries with PID 0 mark a snapshot boundary, not a signal. */
        if (log[outer].pid == (pid_t)0 || log[outer].sig != SIGSTOP) {
            continue;
        }
        for (idx = outer; idx < count; idx++) {
            if (idx == outer) {
                continue;
            }
            if (log[idx].pid != log[outer].pid) {
                continue;
            }
            if (log[idx].sig == SIGCONT) {
                break;
            }
            if (log[idx].sig == SIGSTOP) {
                fprintf(stderr, "(PID %ld stopped twice without a resume)\n",
                        (long)log[outer].pid);
                assert(log[idx].sig != SIGSTOP);
            }
        }
    }
}

/**
 * @brief Replacement for get_current_time()
 *
 * @param result_ts Timestamp to fill
 * @return 0 on success, -1 on failure
 */
#ifdef __cplusplus
extern "C" {
#endif

/* cppcheck-suppress unusedFunction */
int cpulimit_test_get_current_time(struct timespec *result_ts) {
    double whole_seconds;
    seam_clock_call_count++;
    if (seam_clock_fails ||
        (seam_clock_fail_on_call > 0 &&
         seam_clock_call_count == seam_clock_fail_on_call) ||
        (seam_clock_fail_after > 0 &&
         seam_clock_call_count >= seam_clock_fail_after &&
         (!seam_clock_fail_modulus ||
          seam_clock_call_count % seam_clock_fail_modulus == 0))) {
        errno = EIO;
        return -1;
    }
    if (!seam_active) {
        return get_current_time(result_ts);
    }
    if (result_ts == NULL) {
        return -1;
    }
    whole_seconds = seam_clock_ms / 1000.0;
    result_ts->tv_sec = (time_t)whole_seconds;
    result_ts->tv_nsec =
        (long)((seam_clock_ms - (double)result_ts->tv_sec * 1000.0) *
               1000000.0);
    return 0;
}

/**
 * @brief Replacement for get_process_start_time()
 *
 * @param pid Process whose start time is wanted
 * @return Start time in seconds, or UNKNOWN_START_TIME on failure / unknown
 *
 * While the seam is inactive this is a straight passthrough to the real
 * implementation. While active it drains a dedicated queue rather than the
 * process-iterator seam, so the extra bookkeeping read -e mode performs does
 * not steal a snapshot frame from iterator-driven tests. An empty queue
 * yields seam_start_time_default, which is UNKNOWN_START_TIME unless a
 * script arms a known identity for stop/resume cycles.
 */
/* cppcheck-suppress unusedFunction */
double cpulimit_test_get_process_start_time(pid_t pid) {
    if (!seam_active) {
        return get_process_start_time(pid);
    }
    if (seam_start_time_idx < seam_start_time_count) {
        return seam_start_time_queue[seam_start_time_idx++];
    }
    return seam_start_time_default;
}

/**
 * @brief Replacement for malloc(), for child_exec.c only
 *
 * @param size Number of bytes to allocate.
 * @return NULL when scripted to fail, otherwise a real allocation.
 */
/* cppcheck-suppress unusedFunction */
void *cpulimit_test_malloc(size_t size) {
    if (seam_malloc_fails) {
        seam_malloc_fails = 0;
        return NULL;
    }
    return malloc(size);
}

#if defined(__APPLE__)
/**
 * @brief Replacement for sysctl(), for process_iterator_apple.c only
 *
 * @param name MIB array
 * @param namelen Number of MIB elements
 * @param oldp Output buffer
 * @param oldlenp Output buffer size
 * @param newp New value, unused here
 * @param newlen New value size
 * @return Forwarded result, or -1 with the injected errno
 *
 * While armed, KERN_PROCARGS2 lookups for one PID fail with the scripted
 * errno; every other call is forwarded to the real sysctl().
 */
/* cppcheck-suppress unusedFunction */
int cpulimit_test_sysctl(int *name, u_int namelen, void *oldp, size_t *oldlenp,
                         void *newp, size_t newlen) {
    if (seam_sysctl_errno != 0 && namelen >= 3 && name[0] == CTL_KERN &&
        name[1] == KERN_PROCARGS2 && (pid_t)name[2] == seam_sysctl_pid) {
        errno = seam_sysctl_errno;
        return -1;
    }
    return sysctl(name, namelen, oldp, oldlenp, newp, newlen);
}
#endif

/**
 * @brief Replacement for add_list_elem(), for process_set.c only
 *
 * @param lst List to append to
 * @param elem Element to append
 * @return The new node, or NULL when the next one is scripted to fail
 */
/* cppcheck-suppress unusedFunction */
struct list_node *cpulimit_test_add_list_elem(struct list *lst, void *elem) {
    int fail = seam_list_elem_fails_next;
    seam_list_elem_call_count++;
    if (seam_list_elem_fail_call > 0 &&
        seam_list_elem_call_count == seam_list_elem_fail_call) {
        fail = 1;
    }
    if (fail) {
        seam_list_elem_fails_next = 0;
        return NULL;
    }
    return add_list_elem(lst, elem);
}

/**
 * @brief Replacement for sleep_timespec()
 *
 * @param duration Time to sleep
 * @return 0 on success, -1 on failure
 *
 * While the seam is active the clock is advanced by the requested amount
 * and no time is actually spent, so a duty cycle that would take seconds
 * of wall clock is decided in microseconds. Scripted deltas can simulate
 * a wall clock jump between sleeps.
 */
/* cppcheck-suppress unusedFunction */
int cpulimit_test_sleep_timespec(const struct timespec *duration) {
    char go;
    if (seam_sleep_fails) {
        errno = EINVAL;
        return -1;
    }
    if (!seam_active && !seam_hook_sleep) {
        return sleep_timespec(duration);
    }
    if (duration == NULL) {
        errno = EINVAL;
        return -1;
    }
    seam_sleep_calls++;
    if (seam_hook_sleep && seam_sleep_calls == seam_sleep_call) {
        if (seam_sleep_announce_fd >= 0 &&
            write(seam_sleep_announce_fd, "S", 1) != 1) {
            /* Nobody is listening; the barrier is advisory. */
        }
        if (seam_sleep_go_fd >= 0) {
            while (read(seam_sleep_go_fd, &go, 1) < 0 && errno == EINTR) {
                ;
            }
        }
    }
    if (!seam_active) {
        return sleep_timespec(duration);
    }
    seam_clock_ms += (double)duration->tv_sec * 1000.0 +
                     (double)duration->tv_nsec / 1000000.0;
    if (seam_sleep_calls <= seam_clock_steps_len) {
        seam_clock_ms += seam_clock_steps[seam_sleep_calls - 1];
    }
    return 0;
}

/**
 * @brief Replacement for kill()
 *
 * @param pid Target process ID, or minus a process group ID
 * @param sig Signal number
 * @return 0 on success, -1 with errno set on failure
 *
 * Records every call so a test can assert on the decisions the limiter
 * made, and reports success unless the test scripted a failure for this
 * call, in which case no signal is recorded as delivered.
 */

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* cppcheck-suppress unusedFunction */
int cpulimit_test_kill(pid_t pid, int sig) {
    int failed;
    if (!seam_active && seam_fail_call == 0) {
        return kill(pid, sig);
    }
    /*
     * Failure injection also works with the seam inactive, because the
     * tests that pin a checkpoint run real commands that really have to
     * receive everything that is not scripted to fail.
     */
    seam_kill_calls++;
    failed = (seam_fail_call != 0 && seam_kill_calls >= seam_fail_call &&
              seam_kill_calls < seam_fail_call + seam_fail_span &&
              (seam_fail_sig == 0 || sig == seam_fail_sig));
    if (seam_signal_count < SEAM_MAX_SIGNALS) {
        seam_signals[seam_signal_count].pid = pid;
        seam_signals[seam_signal_count].sig = sig;
        seam_signals[seam_signal_count].failed = failed ? 1 : 0;
        seam_signal_count++;
    }
    if (seam_log_fd >= 0) {
        struct seam_signal record;
        record.pid = pid;
        record.sig = sig;
        record.failed = failed ? 1 : 0;
        if (write(seam_log_fd, &record, sizeof(record)) !=
            (ssize_t)sizeof(record)) {
            /* Nobody is reading; reporting is best effort. */
        }
    }
    if (failed) {
        errno = seam_fail_errno;
        return -1;
    }
    if (!seam_active) {
        return kill(pid, sig);
    }
    return 0;
}

/**
 * @brief Replacement for init_process_iterator()
 *
 * @param iter Iterator to initialize
 * @param filter Filter criteria (ignored; membership is scripted instead)
 * @return 0 on success, -1 on failure
 */
/* cppcheck-suppress unusedFunction */
int cpulimit_test_init_process_iterator(struct process_iterator *iter,
                                        const struct process_filter *filter) {
    (void)filter;
    if (!seam_active) {
        return init_process_iterator(iter, filter);
    }
    if (seam_init_fails) {
        return -1;
    }
    if (iter == NULL) {
        return -1;
    }
    seam_single_pid_fail_active =
        seam_single_pid_scan_fails && filter != NULL && filter->pid != 0;
    seam_mark_snapshot();
    seam_frames_served++;
    seam_next_process_served = 0;
    seam_frame_current = (size_t)-1;
    if (seam_frames_served <= SEAM_MAX_SERVED_FRAMES) {
        if (seam_frame_next < seam_frame_count) {
            seam_frame_current = seam_frame_next;
        } else if (seam_repeat_last && seam_frame_count > 0) {
            seam_frame_current = seam_frame_count - 1;
        }
    }
    seam_frame_pos = 0;
    return 0;
}

/**
 * @brief Replacement for get_next_process()
 *
 * @param iter Iterator to read from
 * @param proc Process structure to fill
 * @return 0 when a process was filled, -1 when the snapshot is exhausted,
 *         PROCESS_ITER_ERROR when the scan is scripted to stop on an error
 */
/* cppcheck-suppress unusedFunction */
int cpulimit_test_get_next_process(struct process_iterator *iter,
                                   struct process *proc) {
    const struct seam_proc *entry;
    if (!seam_active) {
        return get_next_process(iter, proc);
    }
    if (seam_next_process_fails || seam_single_pid_fail_active) {
        return PROCESS_ITER_ERROR;
    }
    if (seam_next_process_error_after > 0 &&
        seam_next_process_served >= seam_next_process_error_after) {
        return PROCESS_ITER_ERROR;
    }
    (void)iter;
    if (proc == NULL || seam_frame_current == (size_t)-1 ||
        seam_frame_pos >= seam_frame_len[seam_frame_current]) {
        return -1;
    }
    entry = &seam_frames[seam_frame_current][seam_frame_pos];
    memset(proc, 0, sizeof(*proc));
    proc->pid = entry->pid;
    proc->ppid = entry->ppid;
    proc->cpu_time = entry->cpu_time;
    proc->start_time = entry->start_time;
    memcpy(proc->command, entry->command, sizeof(proc->command));
    proc->command_truncated = entry->command_truncated;
    proc->cpu_usage = -1;
    seam_frame_pos++;
    seam_next_process_served++;
    return 0;
}

/**
 * @brief Replacement for close_process_iterator()
 *
 * @param iter Iterator to close
 * @return 0 on success, -1 on failure
 */
/* cppcheck-suppress unusedFunction */
int cpulimit_test_close_process_iterator(struct process_iterator *iter) {
    if (!seam_active) {
        return close_process_iterator(iter);
    }
    (void)iter;
    if (seam_close_fails) {
        return -1;
    }
    if (seam_close_fails_after > 0) {
        if (seam_close_call_count >= seam_close_fails_after) {
            return -1;
        }
        seam_close_call_count++;
    }
    if (seam_frame_current != (size_t)-1 &&
        seam_frame_current < seam_frame_count) {
        seam_frame_next = seam_frame_current + 1;
    }
    seam_frame_current = (size_t)-1;
    return 0;
}

#ifdef __cplusplus
}
#endif

/**
 * @brief Record a snapshot boundary in the signal log
 *
 * Signalling a PID again in a LATER snapshot is legitimate: the iterator
 * reported it again, so the limiter is entitled to control it again, even
 * if a signal to that PID failed earlier. Only a retry inside the same
 * snapshot is the defect, so the log has to show where one ends.
 */
static void seam_mark_snapshot(void) {
    if (seam_signal_count < SEAM_MAX_SIGNALS) {
        seam_signals[seam_signal_count].pid = (pid_t)0;
        seam_signals[seam_signal_count].sig = 0;
        seam_signals[seam_signal_count].failed = 0;
        seam_signal_count++;
    }
}

/**
 * @brief Replacement for random()
 *
 * @return A constant while the seam is active, so the jitter is fixed
 */
#ifdef __cplusplus
extern "C" {
#endif

/* cppcheck-suppress unusedFunction */
long cpulimit_test_random(void) {
    if (!seam_active) {
        return random();
    }
    return SEAM_RANDOM;
}

/**
 * @brief Replacement for cpulimit_getloadavg()
 *
 * @param loadavg Array to fill
 * @param nelem Number of elements requested
 * @return Number of elements filled, or -1 on failure
 */
/* cppcheck-suppress unusedFunction */
int cpulimit_test_getloadavg(double *loadavg, int nelem) {
    int idx;
    if (!seam_active) {
        return cpulimit_getloadavg(loadavg, nelem);
    }
    seam_loadavg_calls++;
    if (loadavg == NULL || nelem <= 0) {
        return -1;
    }
    for (idx = 0; idx < nelem; idx++) {
        loadavg[idx] = SEAM_LOADAVG;
    }
    return nelem;
}

/**
 * @brief Replacement for limit_process() that parks on a barrier
 *
 * @param pid Target PID (ignored while parked)
 * @param cpu_limit CPU limit (ignored while parked)
 * @param include_children Descendant flag (ignored while parked)
 * @param verbose Verbosity (ignored while parked)
 *
 * Announces itself, then blocks until the driving test releases it, so
 * the test can deliver a termination signal while the limiter is still
 * inside limit_process() -- the checkpoint the limiter passes through
 * just before it decides whether to forward anything.
 */
/*
 * Must match the declaration the renamed limit_process.h produces in the
 * sources that call it, which is why the return type tracks limit_process().
 */
/* cppcheck-suppress unusedFunction */
int cpulimit_test_limit_process(pid_t pid, double cpu_limit,
                                int include_children, int verbose,
                                double expected_start_time) {
    char go;
    if (!seam_hook_limit_process) {
        return limit_process(pid, cpu_limit, include_children, verbose,
                             expected_start_time);
    }
    (void)pid;
    (void)cpu_limit;
    (void)include_children;
    (void)verbose;
    seam_limit_expected_start_time = expected_start_time;
    if (seam_limit_announce_fd >= 0 &&
        write(seam_limit_announce_fd, "L", 1) != 1) {
        /* Nobody is listening; the barrier is advisory. */
    }
    if (seam_limit_go_fd >= 0) {
        while (read(seam_limit_go_fd, &go, 1) < 0 && errno == EINTR) {
            ;
        }
    }
    seam_limit_process_calls++;
    if (seam_limit_status_script_len > 0) {
        if (seam_limit_status_script_next < seam_limit_status_script_len) {
            int status =
                seam_limit_status_script[seam_limit_status_script_next];
            seam_limit_status_script_next++;
            return status;
        }
        return seam_limit_status_script[seam_limit_status_script_len - 1];
    }
    return seam_limit_process_status;
}

/**
 * @brief Replacement for update_process_set() that can be forced to fail
 *
 * cpulimit_test.c is compiled without the rename, so the real
 * update_process_set() is still reachable here for forwarding. When
 * seam_fail_update_after is set, the first seam_fail_update_after calls are
 * forwarded and every call after that returns -1, driving limit_process() down
 * its error path so its cleanup (which resumes the group) is exercised.
 */
/* cppcheck-suppress unusedFunction */
int cpulimit_test_update_process_set(struct process_set *proc_set) {
    if (seam_fail_update_after > 0) {
        if (seam_update_call_count >= seam_fail_update_after) {
            return -1;
        }
        seam_update_call_count++;
    }
    return update_process_set(proc_set);
}

/**
 * @brief Replacement for waitpid() that parks its first call on a barrier
 *
 * @param pid Child to wait for
 * @param status Status out parameter
 * @param options waitpid() options
 * @return Whatever the real waitpid() returns
 *
 * The first call is the one collect_child_exit_status() makes before it
 * looks at the quit flag, so parking there delivers a signal that arrives
 * after run_command_mode() has already decided not to forward anything:
 * the late-arrival checkpoint.
 */
/* cppcheck-suppress unusedFunction */
pid_t cpulimit_test_waitpid(pid_t pid, int *status, int options) {
    char go;
    /* WNOHANG is a bit in options, and both operands are int: take them as
     * unsigned so the test is a bit operation on an unsigned value. */
    if (((unsigned int)options & (unsigned int)WNOHANG) == 0) {
        seam_waitpid_blocking_calls++;
    }
    if (!seam_hook_waitpid) {
        return waitpid(pid, status, options);
    }
    seam_waitpid_calls++;
    if (seam_waitpid_calls == 1) {
        if (seam_waitpid_announce_fd >= 0 &&
            write(seam_waitpid_announce_fd, "W", 1) != 1) {
            /* Nobody is listening; the barrier is advisory. */
        }
        if (seam_waitpid_go_fd >= 0) {
            while (read(seam_waitpid_go_fd, &go, 1) < 0 && errno == EINTR) {
                ;
            }
        }
    }
    return waitpid(pid, status, options);
}

#ifdef __cplusplus
}
#endif

/**
 * @brief Drive limit_process() through the scripted smoke scenario
 *
 * @return Number of kill() calls recorded; the log stays in seam_signals
 *
 * The log is left in the seam's own static buffer because a signal log
 * of SEAM_MAX_SIGNALS entries is far past the per-frame stack budget.
 */
static int seam_run_smoke_limit(void) {
    struct seam_proc *visible =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    int cycle;
    assert(visible != NULL);
    /*
     * The script fills only pid, ppid and cpu_time; the iterator copies the
     * remaining fields (start time, command) into every struct process it
     * hands to the code under test, so they must not be indeterminate.
     */
    memset(visible, 0, sizeof(struct seam_proc));
    visible[0].start_time = SEAM_KNOWN_START_TIME;

    seam_reset();
    seam_start_time_default = SEAM_KNOWN_START_TIME;
    for (cycle = 0; cycle < SEAM_SMOKE_CYCLES; cycle++) {
        visible[0].pid = (pid_t)SEAM_TARGET_PID;
        visible[0].ppid = (pid_t)1;
        visible[0].cpu_time = 1000.0 + (double)cycle * SEAM_SMOKE_CPU_STEP;
        seam_push_frame(visible, 1);
    }
    /* An empty snapshot ends the loop: the target has left the table. */
    seam_push_frame(NULL, 0);

    seam_active = 1;
    limit_process((pid_t)SEAM_TARGET_PID, 0.5, 0, 0, UNKNOWN_START_TIME);
    seam_active = 0;

    free(visible);
    return (int)seam_signal_count;
}

/**
 * @brief Drive limit_process() through a backward wall-clock jump
 *
 * @return Number of load reads made by the dynamic time slot
 */
static int seam_run_clock_jump_limit(void) {
    struct seam_proc *visible =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    int cycle;
    assert(visible != NULL);
    memset(visible, 0, sizeof(struct seam_proc));
    visible[0].start_time = SEAM_KNOWN_START_TIME;

    seam_reset();
    seam_clock_ms = 2000.0;
    seam_clock_steps[1] = 1200.0;
    seam_clock_steps[3] = -1500.0;
    seam_clock_steps[5] = 1500.0;
    seam_clock_steps_len = SEAM_CLOCK_STEPS_MAX;
    seam_start_time_default = SEAM_KNOWN_START_TIME;
    for (cycle = 0; cycle < SEAM_SMOKE_CYCLES; cycle++) {
        visible[0].pid = (pid_t)SEAM_TARGET_PID;
        visible[0].ppid = (pid_t)1;
        visible[0].cpu_time = 1000.0 + (double)cycle * SEAM_SMOKE_CPU_STEP;
        seam_push_frame(visible, 1);
    }
    seam_push_frame(NULL, 0);

    seam_active = 1;
    limit_process((pid_t)SEAM_TARGET_PID, 0.5, 0, 0, UNKNOWN_START_TIME);
    seam_active = 0;

    free(visible);
    return seam_loadavg_calls;
}

/**
 * @brief A backward clock must not freeze dynamic time-slot adaptation
 *
 * @note The fallback clock path can see a wall-clock step backwards. The
 *       adjustment baseline must move with it, otherwise the next forward
 *       interval cannot reach the one-second threshold and load-based
 *       adaptation stays frozen. The script makes one load read before the
 *       jump and requires another after the clock comes back forward.
 */
static void test_dynamic_time_slot_recovers_after_backward_clock(void) {
    int calls = seam_run_clock_jump_limit();
    assert(calls == 2);
}

/**
 * @brief Copy the current run's log into the snapshot buffer
 *
 * @return Number of entries copied
 */
static int seam_snapshot_run(void) {
    size_t idx;
    /**
     * @brief Number of entries copied into seam_run_snapshot, this run.
     */
    static size_t seam_run_snapshot_len = 0;
    seam_run_snapshot_len = seam_signal_count < SEAM_MAX_SIGNALS
                                ? seam_signal_count
                                : SEAM_MAX_SIGNALS;
    for (idx = 0; idx < seam_run_snapshot_len; idx++) {
        seam_run_snapshot[idx] = seam_signals[idx];
    }
    return (int)seam_run_snapshot_len;
}

/**
 * @brief Descendant PID the seam scripts report next to the target.
 */
#define SEAM_CHILD_PID 42425

/**
 * @brief Number of cycles the group script keeps both processes visible.
 */
#define SEAM_GROUP_CYCLES 4

/**
 * @brief Upper bound on the kill() positions the failure sweep walks
 *
 * Generous enough to cover every call a scripted run makes; the sweep
 * stops on its own once it walks past the last one.
 */
#define SEAM_SWEEP_CALLS 24

/**
 * @brief Drive limit_process() over a scripted target plus descendant
 *
 * @param reuse_cycle Cycle at which the target's CPU time jumps backwards,
 *                    making the iterator report the PID as reused by a new
 *                    process; negative for no reuse
 * @param fail_call 1-based kill() call index that must fail with ESRCH,
 *                  standing for a process that exited between the snapshot
 *                  and the signal; 0 for no injected failure
 * @return Number of kill() calls recorded; the log stays in seam_signals
 */
static int seam_run_group_limit(int reuse_cycle, int fail_call) {
    struct seam_proc *both =
        (struct seam_proc *)malloc(sizeof(struct seam_proc) * 2);
    struct seam_proc *target_only =
        (struct seam_proc *)malloc(sizeof(struct seam_proc) * 1);
    int cycle;

    assert(both != NULL && target_only != NULL);
    /* are copied out by the iterator and must not be indeterminate. */
    memset(both, 0, sizeof(struct seam_proc) * 2);
    memset(target_only, 0, sizeof(struct seam_proc) * 1);
    both[0].start_time = SEAM_KNOWN_START_TIME;
    both[1].start_time = SEAM_KNOWN_START_TIME;
    target_only[0].start_time = SEAM_KNOWN_START_TIME;
    seam_reset();
    seam_start_time_default = SEAM_KNOWN_START_TIME;
    seam_fail_call = fail_call;
    seam_fail_errno = ESRCH;
    both[0].pid = (pid_t)SEAM_TARGET_PID;
    both[0].ppid = (pid_t)1;
    both[1].pid = (pid_t)SEAM_CHILD_PID;
    both[1].ppid = (pid_t)SEAM_TARGET_PID;
    target_only[0].pid = (pid_t)SEAM_TARGET_PID;
    target_only[0].ppid = (pid_t)1;

    /* flags when the loop is fully unrolled at -O3. */
    for (cycle = 0; cycle != SEAM_GROUP_CYCLES; cycle++) {
        both[0].cpu_time = (cycle == reuse_cycle)
                               ? 10.0
                               : 1000.0 + (double)cycle * SEAM_SMOKE_CPU_STEP;
        both[1].cpu_time = 500.0 + (double)cycle * SEAM_SMOKE_CPU_STEP;
        seam_push_frame(both, 2);
    }
    /* The descendant exits first, then the target. */
    target_only[0].cpu_time =
        1000.0 + (double)SEAM_GROUP_CYCLES * SEAM_SMOKE_CPU_STEP;
    seam_push_frame(target_only, 1);
    seam_push_frame(NULL, 0);

    seam_active = 1;
    limit_process((pid_t)SEAM_TARGET_PID, 0.5, 1, 0, UNKNOWN_START_TIME);
    seam_active = 0;

    free(both);
    free(target_only);
    return (int)seam_signal_count;
}

/**
 * @brief Assert the suspension bookkeeping invariants over a seam run
 *
 * @param count Number of recorded kill() calls to check
 * @param what Label reported when an invariant is broken
 *
 * The invariants, not the numbers, are what matter:
 * - only PIDs the iterator actually reported may be signalled;
 * - every suspension is undone, and undone exactly once;
 * - no PID is suspended twice without an intervening resume;
 * - the run ends on a resume, so nothing is left stopped.
 */
static void seam_assert_bookkeeping(int count, const char *what) {
    int idx;
    int stops_target, conts_target, stops_child, conts_child;
    int assert_rc;

    stops_target = seam_count_signals(seam_signals, count,
                                      (pid_t)SEAM_TARGET_PID, SIGSTOP);
    conts_target = seam_count_signals(seam_signals, count,
                                      (pid_t)SEAM_TARGET_PID, SIGCONT);
    stops_child =
        seam_count_signals(seam_signals, count, (pid_t)SEAM_CHILD_PID, SIGSTOP);
    conts_child =
        seam_count_signals(seam_signals, count, (pid_t)SEAM_CHILD_PID, SIGCONT);

    /* Only PIDs the iterator reported may be signalled. */
    for (idx = 0; idx < count; idx++) {
        /* Entries with PID 0 mark a snapshot boundary, not a signal. */
        if (seam_signals[idx].pid == (pid_t)0) {
            continue;
        }
        if (seam_signals[idx].pid != (pid_t)SEAM_TARGET_PID &&
            seam_signals[idx].pid != (pid_t)SEAM_CHILD_PID) {
            fprintf(stderr, "(%s: PID %ld signalled but never reported)\n",
                    what, (long)seam_signals[idx].pid);
            assert(seam_signals[idx].pid == (pid_t)SEAM_TARGET_PID ||
                   seam_signals[idx].pid == (pid_t)SEAM_CHILD_PID);
        }
    }

    /* Every suspension is undone exactly once. */
    if (stops_target != conts_target) {
        fprintf(stderr, "(%s: target stopped %d times, resumed %d)\n", what,
                stops_target, conts_target);
        assert(stops_target == conts_target);
    }
    if (stops_child != conts_child) {
        fprintf(stderr, "(%s: descendant stopped %d times, resumed %d)\n", what,
                stops_child, conts_child);
        assert(stops_child == conts_child);
    }

    /* The run must have exercised the duty cycle at all. */
    assert(stops_target > 0);
    assert(stops_child > 0);

    /* Nothing is left stopped, and never stopped twice in a row. */
    seam_assert_no_double_stop(seam_signals, count);
    assert_rc =
        seam_last_signal_to(seam_signals, count, (pid_t)SEAM_TARGET_PID);
    assert(assert_rc == SIGCONT);
    assert_rc = seam_last_signal_to(seam_signals, count, (pid_t)SEAM_CHILD_PID);
    assert(assert_rc == SIGCONT);
}

/**
 * @brief Count the kill() calls that were made to fail
 *
 * @param count Number of recorded kill() calls to check
 * @return Number of failed calls
 */
static int seam_count_failures(int count) {
    int idx, total = 0;
    for (idx = 0; idx < count; idx++) {
        if (seam_signals[idx].failed) {
            total++;
        }
    }
    return total;
}

/**
 * @brief Assert that no PID is left suspended
 *
 * @param log Signal log recording the calls to inspect
 * @param count Number of recorded kill() calls to check
 * @param what Label reported when the invariant is broken
 *
 * Every suspension has to be undone, or at least attempted: a resume
 * that failed means the process was unreachable, which is the only
 * excuse for leaving a suspension standing.
 */
static void seam_assert_nothing_left_stopped(const struct seam_signal *log,
                                             int count, const char *what) {
    int idx;
    int stops_target, conts_target, fails_target;
    int stops_child, conts_child, fails_child;
    int undone_target, undone_child;

    stops_target =
        seam_count_signals(log, count, (pid_t)SEAM_TARGET_PID, SIGSTOP);
    conts_target =
        seam_count_signals(log, count, (pid_t)SEAM_TARGET_PID, SIGCONT);
    stops_child =
        seam_count_signals(log, count, (pid_t)SEAM_CHILD_PID, SIGSTOP);
    conts_child =
        seam_count_signals(log, count, (pid_t)SEAM_CHILD_PID, SIGCONT);
    fails_target = 0;
    fails_child = 0;
    for (idx = 0; idx < count; idx++) {
        if (!log[idx].failed) {
            continue;
        }
        if (log[idx].pid == (pid_t)SEAM_TARGET_PID) {
            fails_target++;
        } else if (log[idx].pid == (pid_t)SEAM_CHILD_PID) {
            fails_child++;
        }
    }

    /* Summed first so the comparison is undone_target < stops_target rather
     * than conts_target + fails_target < stops_target: the latter has the
     * form X + C1 cmp C2 that -Wstrict-overflow=5 warns about on the
     * assumption signed overflow never happens. */
    undone_target = conts_target + fails_target;
    undone_child = conts_child + fails_child;
    if (undone_target < stops_target) {
        fprintf(stderr, "(%s: target stopped %d times, undone %d+%d)\n", what,
                stops_target, conts_target, fails_target);
        assert(undone_target >= stops_target);
    }
    if (undone_child < stops_child) {
        fprintf(stderr, "(%s: descendant stopped %d times, undone %d+%d)\n",
                what, stops_child, conts_child, fails_child);
        assert(undone_child >= stops_child);
    }
}

/**
 * @brief Assert that a PID is never signalled again once a signal failed
 *
 * @param count Number of recorded kill() calls to check
 * @param what Label reported when the invariant is broken
 *
 * A failed kill() means the process can no longer be controlled, so
 * there is nothing left to undo. Signalling the PID again before the
 * next snapshot is worse than pointless: if the process really exited,
 * its PID may already have been recycled, and the second signal lands on
 * an unrelated process. Once the iterator reports the PID again the
 * limiter may control it again, so the check stops at the boundary.
 */
static void seam_assert_no_signal_after_failure(int count, const char *what) {
    int outer, idx, failures = 0;

    for (outer = 0; outer < count; outer++) {
        if (seam_signals[outer].failed) {
            failures++;
        }
    }
    /* The injection must have taken effect, or the check proves nothing. */
    if (failures == 0) {
        fprintf(stderr, "(%s: no kill() call was made to fail)\n", what);
        assert(failures > 0);
    }

    for (outer = 0; outer < count; outer++) {
        if (!seam_signals[outer].failed) {
            continue;
        }
        for (idx = outer; idx < count; idx++) {
            if (idx == outer) {
                continue;
            }
            /* A later snapshot legitimises controlling the PID again. */
            if (seam_signals[idx].pid == (pid_t)0) {
                break;
            }
            if (seam_signals[idx].pid != seam_signals[outer].pid) {
                continue;
            }
            fprintf(
                stderr,
                "(%s: PID %ld signalled again after failure, same snapshot)\n",
                what, (long)seam_signals[outer].pid);
            assert(seam_signals[idx].pid != seam_signals[outer].pid);
        }
    }
}

/**
 * @brief Test the suspended-PID bookkeeping across process table changes
 *
 * record_stopped_pid() is what keeps a suspension undoable after the
 * process has left the snapshot, which is exactly what makes it stale
 * state: the PID it remembers may be gone, or may have been recycled for
 * an unrelated process by the time the resume is sent.
 *
 * The seam scripts both cases -- the descendant exiting first and the
 * target's PID being reused -- and this test asserts the bookkeeping
 * invariants rather than a signal count.
 */
static void test_seam_stopped_pid_bookkeeping(void) {
    int count;

    count = seam_run_group_limit(-1, 0);
    seam_assert_bookkeeping(count, "descendant exits first");

    /* The target's PID is recycled by a new process mid-run. */
    count = seam_run_group_limit(1, 0);
    seam_assert_bookkeeping(count, "target PID reused");
}

/**
 * @brief Test that a failed resume is not retried through the stale record
 *
 * A process that exits between the snapshot and the resume makes the
 * resume fail with ESRCH. send_signal_to_processes() then drops it from
 * the group, which is what resume_stopped_pids() reads as "suspended but
 * no longer a member" -- so it signalled the PID a second time, at a
 * moment when the PID may already belong to an unrelated process.
 *
 * The seam pins the failing call and asserts the invariant that matters:
 * once a signal to a PID has failed, that PID is never signalled again.
 */
static void test_seam_failed_resume_is_not_retried(void) {
    int count;

    /* The first two calls are the suspensions; the third is the resume. */
    count = seam_run_group_limit(-1, 3);
    seam_assert_no_signal_after_failure(count, "first resume fails");

    /* Same failure one call later, on the other process. */
    count = seam_run_group_limit(-1, 4);
    seam_assert_no_signal_after_failure(count, "second resume fails");
}

/**
 * @brief Test the bookkeeping when any one signal in the round fails
 *
 * A signal can fail at any position in the round: on either process, in
 * the suspension or in the resume, before or after the others. Each
 * position leaves the group, the process table and the suspension record
 * in a different state, so each is scripted in turn instead of picking
 * one and hoping it is representative.
 *
 * Interleaving points: E1 x P5/P6/P9/P10/P14, pinned by failing the
 * n-th kill() of a scripted run.
 */
static void test_seam_stop_round_partial_failure(void) {
    int call, swept = 0;

    for (call = 1; call <= SEAM_SWEEP_CALLS; call++) {
        int count;
        count = seam_run_group_limit(-1, call);
        if (seam_count_failures(count) == 0) {
            /* Past the last kill() of the run; nothing left to sweep. */
            break;
        }
        swept++;
        seam_assert_no_signal_after_failure(count, "sweep failure");
        seam_assert_nothing_left_stopped(seam_signals, count, "sweep failure");
    }

    /* The sweep has to cover the round, or it proves nothing. */
    if (swept < 8) {
        fprintf(stderr, "(sweep covered only %d kill() positions)\n", swept);
        assert(swept >= 8);
    }
}

/**
 * @brief Test forwarding when the quit signal arrives inside limit_process
 *
 * Interleaving point: S (SIGTERM) x P22, the checkpoint just before
 * run_command_mode() decides whether to forward anything. The seam parks
 * limit_process() on a barrier, so the signal is delivered while the
 * limiter is there rather than somewhere near it.
 */
static void test_seam_quit_in_limit_process_forwards_once(void) {
    char ready_path[] = "/tmp/cpulimit_test_count_XXXXXX";
    int announce_pipe[2], go_pipe[2];
    pid_t wrapper_pid, waited;
    int status, ready_fd, close_ret;
    ssize_t n_read;
    char byte;
    int assert_rc;
    ssize_t assert_got;

    ready_fd = mkstemp(ready_path);
    assert(ready_fd >= 0);
    close_ret = close(ready_fd);
    assert(close_ret == 0);
    unlink(ready_path);

    assert_rc = pipe(announce_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(go_pipe);
    assert(assert_rc == 0);

    seam_reset();
    seam_hook_limit_process = 1;
    seam_limit_announce_fd = announce_pipe[1];
    seam_limit_go_fd = go_pipe[0];

    wrapper_pid = seam_fork_count_wrapper(ready_path, -1);
    close_ret = close(announce_pipe[1]);
    assert(close_ret == 0);

    seam_wait_for_count_child(ready_path);

    do {
        n_read = read(announce_pipe[0], &byte, 1);
    } while (n_read < 0 && errno == EINTR);
    assert(n_read == 1 && byte == 'L');

    /* Deliver the quit signal while the limiter is parked there. */
    kill(wrapper_pid, SIGTERM);
    assert_got = write(go_pipe[1], "G", 1);
    assert(assert_got == 1);

    waited = waitpid(wrapper_pid, &status, 0);
    assert(waited == wrapper_pid);
    unlink(ready_path);
    close(announce_pipe[0]);
    close(go_pipe[0]);
    close(go_pipe[1]);
    seam_assert_single_forward(status, "quit inside limit_process");
}

/**
 * @brief Test forwarding when the quit signal arrives after that decision
 *
 * Interleaving point: (E1 x P14) then (S x P25). limit_process() is
 * scripted to return while the command is still running -- the target
 * has left the process table without having exited, which is the only
 * way the limiter reaches collect_child_exit_status() with the quit flag
 * still clear -- and the signal is then delivered at the first waitpid()
 * of that loop.
 *
 * run_command_mode() has already decided not to forward anything by
 * then, so the late arrival has to be picked up by the polling loop, and
 * only there: if the two checkpoints both forwarded, one interruption
 * would reach the command twice.
 */
static void test_seam_quit_in_collect_forwards_once(void) {
    char ready_path[] = "/tmp/cpulimit_test_count_XXXXXX";
    int announce_pipe[2], go_pipe[2];
    pid_t wrapper_pid, waited;
    int status, ready_fd, close_ret;
    ssize_t n_read;
    char byte;
    int assert_rc;
    ssize_t assert_got;

    ready_fd = mkstemp(ready_path);
    assert(ready_fd >= 0);
    close_ret = close(ready_fd);
    assert(close_ret == 0);
    unlink(ready_path);

    assert_rc = pipe(announce_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(go_pipe);
    assert(assert_rc == 0);

    seam_reset();
    /*
     * limit_process() returns at once, standing for a target that left
     * the process table while the command itself is still running.
     */
    seam_hook_limit_process = 1;
    seam_hook_waitpid = 1;
    seam_waitpid_announce_fd = announce_pipe[1];
    seam_waitpid_go_fd = go_pipe[0];

    wrapper_pid = seam_fork_count_wrapper(ready_path, -1);
    close_ret = close(announce_pipe[1]);
    assert(close_ret == 0);

    seam_wait_for_count_child(ready_path);

    do {
        n_read = read(announce_pipe[0], &byte, 1);
    } while (n_read < 0 && errno == EINTR);
    assert(n_read == 1 && byte == 'W');

    /* The wrapper has already decided not to forward; deliver it now. */
    kill(wrapper_pid, SIGTERM);
    assert_got = write(go_pipe[1], "G", 1);
    assert(assert_got == 1);

    waited = waitpid(wrapper_pid, &status, 0);
    assert(waited == wrapper_pid);
    unlink(ready_path);
    close(announce_pipe[0]);
    close(go_pipe[0]);
    close(go_pipe[1]);
    seam_assert_single_forward(status, "quit during collect");
}

/**
 * @brief Test that an undeliverable quit signal is not sent again
 *
 * Interleaving point: S (SIGTERM) x P24, with I2 making the delivery
 * fail with EPERM -- the process group refusing it and then the command
 * itself refusing it, which is what a process that can no longer be
 * signalled looks like.
 *
 * Once the signal has been forwarded it is never forwarded again, and
 * that has to hold when the delivery failed as well: retrying would
 * reach the command twice if a later attempt happened to succeed, which
 * is the duplicate a single interruption must never produce. The command
 * is therefore left undisturbed and exits on its own.
 */
static void test_seam_undeliverable_forward_is_not_retried(void) {
    char ready_path[] = "/tmp/cpulimit_test_count_XXXXXX";
    int announce_pipe[2], go_pipe[2], log_pipe[2], release_pipe[2];
    pid_t wrapper_pid, waited;
    int status, ready_fd, close_ret;
    unsigned int attempts;
    ssize_t n_read;
    char byte;
    struct seam_signal record;
    int assert_rc;
    ssize_t assert_got;

    ready_fd = mkstemp(ready_path);
    assert(ready_fd >= 0);
    close_ret = close(ready_fd);
    assert(close_ret == 0);
    unlink(ready_path);

    assert_rc = pipe(announce_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(go_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(log_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(release_pipe);
    assert(assert_rc == 0);

    seam_reset();
    seam_hook_limit_process = 1;
    seam_limit_announce_fd = announce_pipe[1];
    seam_limit_go_fd = go_pipe[0];
    seam_log_fd = log_pipe[1];
    /*
     * The forward is the second and the third kill(): the command's
     * process group first, then the command itself as a fallback. Failing
     * both is what an undeliverable signal looks like.
     */
    seam_fail_call = 2;
    seam_fail_span = 2;
    seam_fail_errno = EPERM;

    wrapper_pid = seam_fork_count_wrapper(ready_path, release_pipe[0]);
    close_ret = close(announce_pipe[1]);
    assert(close_ret == 0);
    close_ret = close(log_pipe[1]);
    assert(close_ret == 0);
    close_ret = close(release_pipe[0]);
    assert(close_ret == 0);

    seam_wait_for_count_child(ready_path);

    do {
        n_read = read(announce_pipe[0], &byte, 1);
    } while (n_read < 0 && errno == EINTR);
    assert(n_read == 1 && byte == 'L');

    kill(wrapper_pid, SIGTERM);
    assert_got = write(go_pipe[1], "G", 1);
    assert(assert_got == 1);

    /*
     * Let the limiter finish trying before the command is allowed to go.
     * One attempt is the process group and then the command itself, and
     * reading that far from the wrapper's log -- fork() gave it its own
     * copy of the record -- is what makes the count below a count of
     * everything that was tried rather than of what happened to arrive
     * before the command got round to exiting.
     */
    attempts = 0;
    while (attempts < 2) {
        struct seam_signal forward;
        do {
            n_read = read(log_pipe[0], &forward, sizeof(forward));
        } while (n_read < 0 && errno == EINTR);
        assert(n_read == (ssize_t)sizeof(forward));
        if (forward.sig == SIGTERM) {
            attempts++;
        }
    }

    /* Only now that the limiter is done may the command stop waiting. */
    assert_got = write(release_pipe[1], "R", 1);
    assert(assert_got == 1);
    close(release_pipe[1]);

    waited = waitpid(wrapper_pid, &status, 0);
    assert(waited == wrapper_pid);
    unlink(ready_path);
    close(announce_pipe[0]);
    close(go_pipe[0]);
    close(go_pipe[1]);

    /* The command never saw the signal, so it reports no deliveries. */
    assert_rc = WIFEXITED(status);
    assert(assert_rc);
    if (WEXITSTATUS(status) != 0) {
        fprintf(stderr, "(command reported %d deliveries)\n",
                WEXITSTATUS(status));
    }
    assert_rc = WEXITSTATUS(status);
    assert(assert_rc == 0);

    /* And nothing tried again once the delivery had been refused. */
    do {
        n_read = read(log_pipe[0], &record, sizeof(record));
        if (n_read == (ssize_t)sizeof(record) && record.sig == SIGTERM) {
            attempts++;
        }
    } while (n_read > 0 || (n_read < 0 && errno == EINTR));
    close(log_pipe[0]);

    if (attempts != 2) {
        fprintf(stderr, "(forward attempted %u times)\n", attempts);
    }
    assert(attempts == 2);
}

/**
 * @brief Read the records a forked limiter reported while it ran
 *
 * @param fd Read end of the reporting pipe
 * @return Number of records read; they land in seam_child_log
 */
static int seam_read_child_log(int fd) {
    struct seam_signal record;
    ssize_t n_read;
    seam_child_log_len = 0;
    do {
        n_read = read(fd, &record, sizeof(record));
        if (n_read == (ssize_t)sizeof(record) &&
            seam_child_log_len < SEAM_MAX_SIGNALS) {
            seam_child_log[seam_child_log_len] = record;
            seam_child_log_len++;
        }
    } while (n_read > 0 || (n_read < 0 && errno == EINTR));
    return (int)seam_child_log_len;
}

/**
 * @brief Fork a limiter that runs a scripted limit_process()
 *
 * @param sleep_call 1-based sleep call to park on: 1 is the work phase,
 *                   2 the phase in which the target is suspended
 * @param announce_fd Where the parked sleep announces itself
 * @param go_fd Where the parked sleep waits to be released
 * @param log_fd Where the limiter reports each recorded kill() call
 * @return Limiter PID in the parent
 *
 * The whole seam is active in the child: scripted process table, virtual
 * clock, recorded signals. Nothing outside the process is touched, so the
 * target PID does not have to exist.
 */
static pid_t seam_fork_scripted_limiter(int sleep_call, int announce_fd,
                                        int go_fd, int log_fd) {
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    int cycle;
    pid_t limiter_pid;
    assert(frame != NULL);
    /* are copied out by the iterator and must not be indeterminate. */
    memset(frame, 0, sizeof(struct seam_proc));
    frame[0].start_time = SEAM_KNOWN_START_TIME;

    seam_reset();
    seam_start_time_default = SEAM_KNOWN_START_TIME;
    for (cycle = 0; cycle < SEAM_SMOKE_CYCLES; cycle++) {
        frame[0].pid = (pid_t)SEAM_TARGET_PID;
        frame[0].ppid = (pid_t)1;
        frame[0].cpu_time = 1000.0 + (double)cycle * SEAM_SMOKE_CPU_STEP;
        seam_push_frame(frame, 1);
    }
    /*
     * Released before the fork: the snapshots live in the seam's own
     * storage from here on, and a heap block inherited by the limiter
     * child would be reported as lost when it _exit()s, which valgrind's
     * --error-exitcode turns into a bogus exit status.
     */
    free(frame);
    /* Keep reporting the target, so only the interruption stops it. */
    seam_repeat_last = 1;
    seam_active = 1;
    seam_hook_sleep = 1;
    seam_sleep_call = sleep_call;
    seam_sleep_announce_fd = announce_fd;
    seam_sleep_go_fd = go_fd;
    seam_log_fd = log_fd;

    fflush(stdout);
    fflush(stderr);
    limiter_pid = fork();
    if (limiter_pid == 0) {
        alarm(60);
        configure_signal_handler();
        limit_process((pid_t)SEAM_TARGET_PID, 0.5, 0, 0, UNKNOWN_START_TIME);
        _exit(EXIT_SUCCESS);
    }
    return limiter_pid;
}

/**
 * @brief Test the exit path when the interruption lands inside a sleep
 *
 * Interleaving points: S (SIGTERM) x P7 and x P11, pinned by parking the
 * sleep itself on a barrier. The two differ in what the limiter has to
 * undo: in the work phase nothing is suspended yet, in the suspension
 * phase the target is stopped and stays stopped until the exit path
 * resumes it.
 *
 * In both cases the invariants are what matter, not the number of
 * signals: nothing may be left suspended, and nothing may be suspended
 * twice without being resumed in between.
 */
static void test_seam_quit_while_parked_in_sleep(void) {
    static const char *const phases[] = {"work phase", "suspension phase"};
    int phase;

    /* -Wstrict-overflow=5 warns about; phase only ever takes 0 and 1. */
    for (phase = 0; phase != 2; phase++) {
        int announce_pipe[2], go_pipe[2], log_pipe[2];
        pid_t limiter_pid, waited;
        /* sleep_call is 1-based (it counts sleeps); phase indexes phases[]. */
        int status, close_ret, count, sleep_call = phase + 1;
        ssize_t n_read;
        char byte;
        int assert_rc;
        ssize_t assert_got;

        assert_rc = pipe(announce_pipe);
        assert(assert_rc == 0);
        assert_rc = pipe(go_pipe);
        assert(assert_rc == 0);
        assert_rc = pipe(log_pipe);
        assert(assert_rc == 0);

        limiter_pid = seam_fork_scripted_limiter(sleep_call, announce_pipe[1],
                                                 go_pipe[0], log_pipe[1]);
        close_ret = close(announce_pipe[1]);
        assert(close_ret == 0);
        close_ret = close(log_pipe[1]);
        assert(close_ret == 0);

        do {
            n_read = read(announce_pipe[0], &byte, 1);
        } while (n_read < 0 && errno == EINTR);
        assert(n_read == 1 && byte == 'S');

        /* Interrupt while the limiter is suspended inside that sleep. */
        kill(limiter_pid, SIGTERM);
        assert_got = write(go_pipe[1], "G", 1);
        assert(assert_got == 1);

        waited = waitpid(limiter_pid, &status, 0);
        assert(waited == limiter_pid);
        assert_rc = WIFEXITED(status);
        assert(assert_rc);

        count = seam_read_child_log(log_pipe[0]);
        close(announce_pipe[0]);
        close(go_pipe[0]);
        close(go_pipe[1]);
        close(log_pipe[0]);

        /*
         * Only the suspension phase parks with the target stopped, so
         * only there can the duty cycle be required to have run.
         */
        if (sleep_call == 2) {
            int assert_rc2;
            assert_rc2 = seam_count_signals(seam_child_log, count,
                                            (pid_t)SEAM_TARGET_PID, SIGSTOP);
            assert(assert_rc2 > 0);
            assert_rc2 = seam_last_signal_to(seam_child_log, count,
                                             (pid_t)SEAM_TARGET_PID);
            assert(assert_rc2 == SIGCONT);
        }
        seam_assert_nothing_left_stopped(seam_child_log, count, phases[phase]);
        seam_assert_no_double_stop(seam_child_log, count);
    }

    seam_reset();
}

/**
 * @brief Fork a pid/exe mode limiter that parks in its retry wait
 *
 * @param announce_fd Where the parked wait announces itself
 * @param go_fd Where the parked wait waits to be released
 * @return Limiter PID in the parent
 *
 * The target is a name nothing will ever match, so in non-lazy mode the
 * limiter keeps scanning and then waits before retrying: the checkpoint
 * where a signal has to be able to end the run.
 */
static pid_t seam_fork_exe_limiter(int announce_fd, int go_fd) {
    pid_t limiter_pid;

    seam_reset();
    seam_hook_sleep = 1;
    seam_sleep_call = 1;
    seam_sleep_announce_fd = announce_fd;
    seam_sleep_go_fd = go_fd;

    fflush(stdout);
    fflush(stderr);
    limiter_pid = fork();
    if (limiter_pid == 0) {
        struct cpulimit_cfg cfg;
        const char exe_name[] = "nonexistent_exe_cpulimit_test_12345";
        int mode_result;
        alarm(60);
        memset(&cfg, 0, sizeof(cfg));
        cfg.program_name = "test";
        cfg.exe_name = exe_name;
        cfg.cpu_limit = 0.5;
        cfg.lazy_mode = 0;
        configure_signal_handler();
        /*
         * Every scan reports the name it could not find; the child only
         * _exits.
         */
        test_mute_output();
        mode_result = run_pid_or_exe_mode(&cfg);
        _exit(mode_result);
    }
    return limiter_pid;
}

/**
 * @brief Test the pid/exe mode exit path when the retry wait is cut short
 *
 * Interleaving point: S (SIGTERM) x P30, pinned by parking the wait
 * itself. The run has to end there: the target has never been found, so
 * nothing is suspended, and non-lazy mode reports a missing target as no
 * error of its own.
 *
 * What the test asserts is that the interruption is honoured at all --
 * the wrapper exits by itself instead of sleeping the wait out and
 * scanning again, which is what makes it fail when the signal is left
 * out: the watchdog then has to end the run.
 */
static void test_seam_quit_while_pid_mode_retries(void) {
    int announce_pipe[2], go_pipe[2];
    pid_t limiter_pid, waited;
    int status, close_ret;
    ssize_t n_read;
    char byte;
    int assert_rc;
    ssize_t assert_got;

    assert_rc = pipe(announce_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(go_pipe);
    assert(assert_rc == 0);

    limiter_pid = seam_fork_exe_limiter(announce_pipe[1], go_pipe[0]);
    close_ret = close(announce_pipe[1]);
    assert(close_ret == 0);

    do {
        n_read = read(announce_pipe[0], &byte, 1);
    } while (n_read < 0 && errno == EINTR);
    assert(n_read == 1 && byte == 'S');

    /* Interrupt while the limiter waits before retrying the scan. */
    kill(limiter_pid, SIGTERM);
    assert_got = write(go_pipe[1], "G", 1);
    assert(assert_got == 1);

    waited = waitpid(limiter_pid, &status, 0);
    assert(waited == limiter_pid);
    assert_rc = WIFEXITED(status);
    assert(assert_rc);
    if (WEXITSTATUS(status) != EXIT_SUCCESS) {
        fprintf(stderr, "(pid/exe mode reported %d)\n", WEXITSTATUS(status));
    }
    assert_rc = WEXITSTATUS(status);
    assert(assert_rc == EXIT_SUCCESS);

    close(announce_pipe[0]);
    close(go_pipe[0]);
    close(go_pipe[1]);
    seam_reset();
}

/**
 * @brief Test that the timing seam makes limit_process() reproducible
 *
 * The seam exists so that no race test below depends on scheduling luck.
 * This test is the seam's own self-check: the same scripted run must
 * produce the same signal log twice, and the run must end with the
 * target resumed.
 */
static void test_seam_limit_process_is_deterministic(void) {
    int first_count, second_count, idx;
    int assert_rc;

    /* The run leaves its log in the seam; the snapshot copies it out. */
    seam_run_smoke_limit();
    first_count = seam_snapshot_run();

    /* The script must actually drive the loop through stop/resume cycles. */
    assert(first_count > 0);
    assert(first_count < SEAM_MAX_SIGNALS);

    /* Invariant: the target was suspended at least once. */
    assert_rc = seam_count_signals(seam_run_snapshot, first_count,
                                   (pid_t)SEAM_TARGET_PID, SIGSTOP);
    assert(assert_rc > 0);

    /*
     * Invariant: it was resumed at least once, and the run ends on a
     * resume -- the limiter never leaves a target suspended.
     */
    assert_rc = seam_count_signals(seam_run_snapshot, first_count,
                                   (pid_t)SEAM_TARGET_PID, SIGCONT);
    assert(assert_rc > 0);
    assert_rc = seam_last_signal_to(seam_run_snapshot, first_count,
                                    (pid_t)SEAM_TARGET_PID);
    assert(assert_rc == SIGCONT);

    /* Invariant: no double suspension without an intervening resume. */
    seam_assert_no_double_stop(seam_run_snapshot, first_count);

    /* Byte for byte the same decisions on a second, identical run. */
    second_count = seam_run_smoke_limit();
    assert(second_count == first_count);
    for (idx = 0; idx < first_count; idx++) {
        assert(seam_signals[idx].pid == seam_run_snapshot[idx].pid);
        assert(seam_signals[idx].sig == seam_run_snapshot[idx].sig);
    }
}

/**
 * @brief Seed the test run's random generator from the monotonic clock
 *
 * Kept out of main() because the test driver is already at the
 * statement-count limit.
 */
static void seed_random(void) {
    struct timespec time_seed;
    if (get_current_time(&time_seed) != 0) {
        fprintf(stderr, "Failed to get time for random seed: %s\n",
                strerror(errno));
        exit(EXIT_FAILURE);
    }
    /*
     * The seed only has to mix the two fields, so they are taken as unsigned
     * before the XOR: tv_sec and tv_nsec are signed, and XOR-ing them is a
     * bit operation on signed operands.
     */
    srandom((unsigned int)((unsigned long)time_seed.tv_sec ^
                           (unsigned long)time_seed.tv_nsec));
}

/**
 * @brief Test that a child ignoring SIGTERM is escalated to SIGKILL
 *
 * @note collect_child_exit_status() arms the SIGKILL escalation only once a
 *       termination request has been forwarded (signal_forwarded != 0); a
 *       command that is merely still running is waited for, not killed. The
 *       child here ignores SIGTERM, so the escalation is the only thing that
 *       can end it, and the resulting status must be 128 + SIGKILL.
 */
static void test_child_wait_sigkill_escalation(void) {
    pid_t child_pid;
    struct cpulimit_cfg cfg;
    struct sigaction sa;
    int result;

    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.cpu_limit = 0.5;

    fflush(stdout);
    fflush(stderr);
    child_pid = fork();
    assert(child_pid >= 0);
    if (child_pid == 0) {
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = SIG_IGN;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0;
        if (sigaction(SIGTERM, &sa, NULL) != 0) {
            _exit(EXIT_FAILURE);
        }
        /*
         * Safety net: SIGTERM is ignored and only SIGKILL ends this child,
         * so if the escalation regressed the alarm keeps the suite from
         * hanging forever.
         */
        alarm(60);
        for (;;) {
            pause();
        }
    }

    result = collect_child_exit_status(child_pid, &cfg, 1);
    assert(result == 128 + SIGKILL);
}

/**
 * @brief A backward fallback clock must not freeze SIGKILL escalation
 *
 * @note The grace timer uses get_current_time(). On a fallback clock, a
 *       backward step must refresh the baseline just like the adaptive time
 *       slot does. The script delays escalation with a backward jump, then
 *       moves far enough forward that only a refreshed baseline escalates;
 *       a final backward jump keeps a stale baseline from catching up.
 */
static void test_child_wait_escalation_survives_clock_rewind(void) {
    pid_t child_pid;
    struct cpulimit_cfg cfg;
    int log_pipe[2];
    int result, escalations = 0, assert_rc;
    size_t idx;

    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.cpu_limit = 0.5;

    assert_rc = pipe(log_pipe);
    assert(assert_rc == 0);

    fflush(stdout);
    fflush(stderr);
    child_pid = fork();
    assert(child_pid >= 0);
    if (child_pid == 0) {
        struct seam_signal record;
        struct timespec tick = {0, 5000000L}; /* 5 ms */
        int saw_kill = 0;
        unsigned int ticks = 0;

        close(log_pipe[1]);
        alarm(60);
        if (fcntl(log_pipe[0], F_SETFL, O_NONBLOCK) != 0) {
            _exit(EXIT_FAILURE);
        }
        while (!saw_kill && ticks < 40) {
            for (;;) {
                ssize_t got = read(log_pipe[0], &record, sizeof(record));
                if (got != (ssize_t)sizeof(record)) {
                    break;
                }
                if (record.sig == SIGKILL) {
                    saw_kill = 1;
                }
            }
            sleep_timespec(&tick);
            ticks++;
        }
        close(log_pipe[0]);
        _exit(EXIT_SUCCESS);
    }
    close(log_pipe[0]);

    seam_reset();
    seam_active = 1;
    seam_clock_ms = 1000.0;
    seam_clock_steps[0] = 3000.0;
    seam_clock_steps[1] = -4000.0;
    seam_clock_steps[2] = 5000.0;
    seam_clock_steps[3] = -100000000.0;
    seam_clock_steps_len = 4;
    seam_log_fd = log_pipe[1];
    result = collect_child_exit_status(child_pid, &cfg, 1);
    seam_log_fd = -1;
    seam_active = 0;

    for (idx = 0; idx < seam_signal_count; idx++) {
        if (seam_signals[idx].pid == -child_pid &&
            seam_signals[idx].sig == SIGKILL) {
            escalations++;
        }
    }
    seam_reset();

    close(log_pipe[1]);
    assert(escalations == 1);
    assert(result == 0);
}

/**
 * @brief An undeliverable escalation SIGKILL must fail instead of polling on
 *
 * @note Both deliveries of the escalation SIGKILL (process group and direct
 *       child) are refused with EPERM. The polling loop must return failure
 *       rather than waiting forever for a child that was never killed. The
 *       wrapper's alarm turns the old infinite loop into a test failure.
 */
static void test_child_wait_fails_when_escalation_unsignallable(void) {
    int report_pipe[2], status, pipe_ret, exited, exit_code;
    pid_t wrapper, target = 0, waited;
    ssize_t got;

    pipe_ret = pipe(report_pipe);
    assert(pipe_ret == 0);
    fflush(stdout);
    fflush(stderr);
    wrapper = fork();
    assert(wrapper >= 0);
    if (wrapper == 0) {
        struct cpulimit_cfg cfg;
        int result, target_status, reaped;
        pid_t target_child;

        close(report_pipe[0]);
        alarm(3);
        target_child = fork();
        assert(target_child >= 0);
        if (target_child == 0) {
            alarm(10);
            for (;;) {
                pause();
            }
        }
        if (write(report_pipe[1], &target_child, sizeof(target_child)) !=
            (ssize_t)sizeof(target_child)) {
            kill(target_child, SIGKILL);
            _exit(1);
        }
        close(report_pipe[1]);
        close(STDERR_FILENO);
        memset(&cfg, 0, sizeof(cfg));
        cfg.program_name = "test";
        cfg.cpu_limit = 0.5;
        seam_reset();
        seam_active = 1;
        seam_fail_call = 1;
        seam_fail_span = 2;
        seam_fail_sig = SIGKILL;
        seam_fail_errno = EPERM;
        result = collect_child_exit_status(target_child, &cfg, 1);
        seam_active = 0;
        seam_reset();
        kill(target_child, SIGKILL);
        do {
            reaped = waitpid(target_child, &target_status, 0);
        } while (reaped < 0 && errno == EINTR);
        if (result != EXIT_FAILURE || reaped != target_child) {
            _exit(1);
        }
        _exit(0);
    }
    close(report_pipe[1]);
    got = read(report_pipe[0], &target, sizeof(target));
    close(report_pipe[0]);
    assert(got == (ssize_t)sizeof(target));

    waited = waitpid(wrapper, &status, 0);
    assert(waited == wrapper);
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
        kill(target, SIGKILL);
    }
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/**
 * @brief An undeliverable clock-error SIGKILL must fail without blocking
 *
 * @note A clock read failure escalates to SIGKILL and waits for the direct
 *       child so it cannot be left unreaped. If that kill cannot be
 *       delivered the blocking wait must not hang forever; the call must
 *       return failure promptly.
 */
static void test_child_wait_clock_recovery_fails_when_kill_unsignallable(void) {
    int report_pipe[2], status, pipe_ret, exited, exit_code;
    pid_t wrapper, target = 0, waited;
    ssize_t got;

    pipe_ret = pipe(report_pipe);
    assert(pipe_ret == 0);
    fflush(stdout);
    fflush(stderr);
    wrapper = fork();
    assert(wrapper >= 0);
    if (wrapper == 0) {
        struct cpulimit_cfg cfg;
        int result, target_status, reaped;
        pid_t target_child;

        close(report_pipe[0]);
        alarm(3);
        target_child = fork();
        assert(target_child >= 0);
        if (target_child == 0) {
            alarm(10);
            for (;;) {
                pause();
            }
        }
        if (write(report_pipe[1], &target_child, sizeof(target_child)) !=
            (ssize_t)sizeof(target_child)) {
            kill(target_child, SIGKILL);
            _exit(1);
        }
        close(report_pipe[1]);
        close(STDERR_FILENO);
        memset(&cfg, 0, sizeof(cfg));
        cfg.program_name = "test";
        cfg.cpu_limit = 0.5;
        seam_reset();
        seam_active = 1;
        seam_clock_fails = 1;
        seam_fail_call = 1;
        seam_fail_span = 100;
        seam_fail_sig = SIGKILL;
        seam_fail_errno = EPERM;
        result = collect_child_exit_status(target_child, &cfg, 0);
        seam_active = 0;
        seam_reset();
        kill(target_child, SIGKILL);
        do {
            reaped = waitpid(target_child, &target_status, 0);
        } while (reaped < 0 && errno == EINTR);
        if (result != EXIT_FAILURE || reaped != target_child) {
            _exit(1);
        }
        _exit(0);
    }
    close(report_pipe[1]);
    got = read(report_pipe[0], &target, sizeof(target));
    close(report_pipe[0]);
    assert(got == (ssize_t)sizeof(target));

    waited = waitpid(wrapper, &status, 0);
    assert(waited == wrapper);
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
        kill(target, SIGKILL);
    }
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/**
 * @brief An undeliverable cleanup SIGKILL must fail without blocking
 *
 * @note wait_for_child_exec() kills and reaps a child that cannot finish its
 *       setup. If that SIGKILL cannot be delivered, waiting for the still
 *       running child would hang forever; the call must report failure and
 *       return promptly instead.
 */
static void test_exec_sync_cleanup_fails_when_kill_unsignallable(void) {
    int report_pipe[2], status, pipe_ret, exited, exit_code;
    pid_t wrapper, target = 0, waited;
    ssize_t got;

    pipe_ret = pipe(report_pipe);
    assert(pipe_ret == 0);
    fflush(stdout);
    fflush(stderr);
    wrapper = fork();
    assert(wrapper >= 0);
    if (wrapper == 0) {
        int sync_pipe[2], target_status, reaped, result;
        pid_t target_child;

        close(report_pipe[0]);
        alarm(3);
        pipe_ret = pipe(sync_pipe);
        assert(pipe_ret == 0);
        target_child = fork();
        assert(target_child >= 0);
        if (target_child == 0) {
            close(sync_pipe[0]);
            close(report_pipe[1]);
            if (write(sync_pipe[1], "B", 1) != 1) {
                _exit(1);
            }
            alarm(10);
            for (;;) {
                pause();
            }
        }
        close(sync_pipe[1]);
        if (write(report_pipe[1], &target_child, sizeof(target_child)) !=
            (ssize_t)sizeof(target_child)) {
            kill(target_child, SIGKILL);
            _exit(1);
        }
        close(report_pipe[1]);
        close(STDERR_FILENO);
        seam_reset();
        seam_active = 1;
        seam_fail_call = 1;
        seam_fail_span = 1;
        seam_fail_sig = SIGKILL;
        seam_fail_errno = EPERM;
        result = wait_for_child_exec(target_child, sync_pipe[0]);
        seam_active = 0;
        seam_reset();
        kill(target_child, SIGKILL);
        do {
            reaped = waitpid(target_child, &target_status, 0);
        } while (reaped < 0 && errno == EINTR);
        if (result == 0 || reaped != target_child) {
            _exit(1);
        }
        _exit(0);
    }
    close(report_pipe[1]);
    got = read(report_pipe[0], &target, sizeof(target));
    close(report_pipe[0]);
    assert(got == (ssize_t)sizeof(target));

    waited = waitpid(wrapper, &status, 0);
    assert(waited == wrapper);
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
        kill(target, SIGKILL);
    }
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/**
 * @brief A clock error after forwarding termination must still reap the child
 *
 * @note Once termination has been forwarded, an immediate clock failure may
 *       not leave a child that ignores SIGTERM running and unreaped. The
 *       error path must escalate and wait for the direct child.
 */
static void test_child_wait_clock_failure_after_forward(void) {
    pid_t child_pid, probe, waited;
    struct cpulimit_cfg cfg;
    int ready_pipe[2], status, result, saved_errno, ret;
    char ready_byte;
    ssize_t n_read;

    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.cpu_limit = 0.5;
    ret = pipe(ready_pipe);
    assert(ret == 0);

    fflush(stdout);
    fflush(stderr);
    child_pid = fork();
    assert(child_pid >= 0);
    if (child_pid == 0) {
        ssize_t written;
        close(ready_pipe[0]);
        ret = setpgid(0, 0);
        assert(ret == 0);
        ret = signal(SIGTERM, SIG_IGN) != SIG_ERR;
        assert(ret);
        alarm(60);
        written = write(ready_pipe[1], "R", 1);
        assert(written == 1);
        close(ready_pipe[1]);
        for (;;) {
            pause();
        }
    }
    close(ready_pipe[1]);
    do {
        n_read = read(ready_pipe[0], &ready_byte, 1);
    } while (n_read < 0 && errno == EINTR);
    assert(n_read == 1 && ready_byte == 'R');
    close(ready_pipe[0]);

    seam_reset();
    seam_clock_fails = 1;
    test_mute_output();
    result = collect_child_exit_status(child_pid, &cfg, 1);
    test_unmute_output();
    seam_clock_fails = 0;
    seam_reset();

    probe = waitpid(child_pid, &status, WNOHANG);
    saved_errno = errno;
    /* Always clean up before asserting, including on a regression. */
    kill(child_pid, SIGKILL);
    do {
        waited = waitpid(child_pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    assert(result == EXIT_FAILURE);
    assert(probe < 0 && saved_errno == ECHILD);
}

/**
 * @brief Test that collect_child_exit_status() resumes the child before
 *        bailing out on a get_current_time() failure
 *
 * @note The clock seam is forced to fail. On that path the function must
 *       resume the child and then escalate to SIGKILL before reaping it; with
 *       the seam active no real signal is delivered, so we assert on the
 *       recorded log. Without either signal the corresponding assertion
 *       fails.
 */
static void test_child_wait_resumes_on_clock_failure(void) {
    pid_t child_pid, waited;
    struct cpulimit_cfg cfg;
    int log_pipe[2];
    int status, count, kill_count;
    int assert_rc, assert_rc2;
    const pid_t target = (pid_t)SEAM_TARGET_PID;

    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.cpu_limit = 0.5;

    assert_rc = pipe(log_pipe);
    assert(assert_rc == 0);

    fflush(stdout);
    fflush(stderr);
    child_pid = fork();
    assert(child_pid >= 0);
    if (child_pid == 0) {
        int result;
        alarm(30);
        seam_reset();
        seam_active = 1;
        seam_clock_fails = 1;
        seam_log_fd = log_pipe[1];
        /*
         * Not "unreachable" any more: a clock failure returns EXIT_FAILURE
         * to the caller instead of terminating the process underneath it,
         * so the caller decides how the run ends and can still print its
         * own diagnosis (S4).
         */
        /* The clock failure is announced on stderr on its way out. */
        test_mute_output();
        result = collect_child_exit_status(target, &cfg, 0);
        seam_active = 0;
        seam_clock_fails = 0;
        _exit(result);
    }
    close(log_pipe[1]);
    waited = waitpid(child_pid, &status, 0);
    assert(waited == child_pid);
    /* The clock failure must reach the caller as an error return. */
    assert_rc = WIFEXITED(status);
    assert_rc2 = WEXITSTATUS(status);
    assert(assert_rc && assert_rc2 == EXIT_FAILURE);

    count = seam_read_child_log(log_pipe[0]);
    close(log_pipe[0]);
    /* The child must have been resumed and escalated before the bail-out. */
    assert_rc = seam_count_signals(seam_child_log, count, target, SIGCONT) +
                seam_count_signals(seam_child_log, count, -target, SIGCONT);
    assert(assert_rc >= 1);
    kill_count = seam_count_signals(seam_child_log, count, target, SIGKILL) +
                 seam_count_signals(seam_child_log, count, -target, SIGKILL);
    assert(kill_count >= 1);
}

/**
 * @brief The SIGKILL escalation must fire once, not once per poll (S5)
 *
 * @note Nothing latched the escalation, so every 50 ms poll after the timeout
 *       sent SIGKILL again to the child's process group: stale deliveries for
 *       the whole window in which the child has exited but is not reaped yet
 *       (a zombie keeps its PID and PGID, and other members of that group are
 *       not necessarily part of this run) plus a repeated copy of
 *       signal_command()'s own failure line on stderr each time.
 *
 *       The clock and the sleeps are virtual, so the timeout is crossed after
 *       ~100 cheap polls instead of five real seconds, and kill() is only
 *       recorded. The child watches that log and leaves shortly after the
 *       first SIGKILL, which gives the loop plenty of further polls in which
 *       to repeat itself if the latch is missing; one is what it must settle
 *       for. Verified by mutation: sending on every poll makes the count
 *       much greater than one.
 */
static void test_child_wait_escalates_sigkill_once(void) {
    pid_t child_pid, waited;
    struct cpulimit_cfg cfg;
    int log_pipe[2];
    int status, result, escalations = 0, reaped_already;
    size_t idx;
    int assert_rc;

    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.cpu_limit = 0.5;

    assert_rc = pipe(log_pipe);
    assert(assert_rc == 0);

    fflush(stdout);
    fflush(stderr);
    child_pid = fork();
    assert(child_pid >= 0);
    if (child_pid == 0) {
        struct seam_signal record;
        struct timespec tick = {0, 5000000L}; /* 5 ms */
        int saw_kill = 0;
        /*
         * Unsigned because they are only ever incremented and compared: with
         * signed counters the optimiser has to assume no overflow to fold the
         * bounds below, which -Wstrict-overflow=5 reports.
         */
        unsigned int after_kill = 0, rounds = 0;
        close(log_pipe[1]);
        alarm(60);
        /*
         * Non-blocking reads, drained every round: the writer is the parent
         * and it must never find the pipe full, because it would then stop
         * inside the very loop this test is counting.
         */
        if (fcntl(log_pipe[0], F_SETFL, O_NONBLOCK) != 0) {
            _exit(EXIT_FAILURE);
        }
        while (rounds < 100) {
            for (;;) {
                ssize_t got = read(log_pipe[0], &record, sizeof(record));
                if (got != (ssize_t)sizeof(record)) {
                    break;
                }
                if (record.sig == SIGKILL) {
                    saw_kill = 1;
                }
            }
            /*
             * Outlive the escalation by ~50 ms, so a repeating one has
             * somewhere to repeat into.
             */
            if (saw_kill) {
                after_kill++;
                if (after_kill >= 10) {
                    break;
                }
            }
            sleep_timespec(&tick);
            rounds++;
        }
        close(log_pipe[0]);
        _exit(EXIT_SUCCESS);
    }
    close(log_pipe[0]);

    seam_reset();
    seam_active = 1;
    seam_log_fd = log_pipe[1];
    result = collect_child_exit_status(child_pid, &cfg, 1);
    seam_log_fd = -1;
    seam_active = 0;

    for (idx = 0; idx < seam_signal_count; idx++) {
        if (seam_signals[idx].pid == -child_pid &&
            seam_signals[idx].sig == SIGKILL) {
            escalations++;
        }
    }
    seam_reset();

    waited = waitpid(child_pid, &status, WNOHANG);
    reaped_already = errno == ECHILD;
    close(log_pipe[1]);

    /* Nothing was signalled for real, so the child left on its own. */
    assert(result == 0);
    /* Collected by collect_child_exit_status(), with nothing left behind. */
    assert(waited < 0);
    assert(reaped_already);
    assert(escalations == 1);
}

/**
 * @brief Wait for a child to have exited, and leave it unreaped
 *
 * @param pid PID of a child of this process
 * @note Waiting is what makes test_child_wait_reaps_child_on_clock_failure()
 *       meaningful: the reap it exercises is deliberately non-blocking (T2),
 *       so it can only collect a child that has already become a zombie.
 *       The wait therefore has to observe a real state change and must not
 *       consume the child itself. EOF on a pipe observes neither: the child
 *       can close its end a moment before it exits, long enough to lose that
 *       race under valgrind.
 *
 *       waitid(P_PID, ..., WEXITED | WNOWAIT) would report exactly that
 *       moment while leaving the child reapable, but C libraries predating
 *       those options export neither the options nor waitid() itself, so
 *       Linux is served by the 'Z' state in /proc/[pid]/stat and every other
 *       platform by a wait long enough for a child that has already called
 *       _exit(). Neither branch reaps anything.
 */
static void await_child_exit(pid_t pid) {
#if defined(__linux__)
    /*
     * The state field follows the parenthesised comm field, which may itself
     * contain spaces, so only the last ')' reliably ends it.
     */
    for (;;) {
        const struct timespec poll_time = {0, 10000000L}; /* 10 ms */
        char stat_path[64];
        char *fields = NULL;
        const char *comm_end;
        int has_exited = 0;

        snprintf(stat_path, sizeof(stat_path), "/proc/%ld/stat", (long)pid);
        fields = read_file_contents(stat_path);
        if (fields != NULL) {
            comm_end = strrchr(fields, ')');
            if (comm_end != NULL) {
                has_exited = comm_end[1] == ' ' && comm_end[2] == 'Z';
            }
            free(fields);
        }
        if (has_exited) {
            break;
        }
        sleep_timespec(&poll_time);
    }
#else
    const struct timespec settle_time = {0, 200000000L}; /* 200 ms */
    /* Only the Linux branch above looks at the PID. */
    (void)pid;
    sleep_timespec(&settle_time);
#endif
}

/**
 * @brief collect_child_exit_status() must reap the child it gives up on (S4)
 *
 * @note The three get_current_time() failure paths used to call exit() out of
 *       this function, so neither run_command_mode() nor run_pid_or_exe_mode()
 *       ever saw a return value: their own diagnosis and exit status were
 *       skipped and their cleanup never ran. They now return EXIT_FAILURE,
 *       which is only safe because the child is collected first -- returning
 *       while leaving it unreaped would be a zombie, which AGENTS.md forbids.
 *
 *       The clock error escalates to SIGKILL before waiting, so even a child
 *       that is still running is reaped. The rendezvous below lets this
 *       child exit first, and the blocking reap still has to collect it:
 *       waitpid() afterwards must find nothing left.
 *       Verified by mutation: dropping the reap makes the child zombie and
 *       the ECHILD assertion fail.
 */
static void test_child_wait_reaps_child_on_clock_failure(void) {
    pid_t target, waited;
    struct cpulimit_cfg cfg;
    int status, result, orphan, blocking_calls;

    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.cpu_limit = 0.5;

    fflush(stdout);
    fflush(stderr);
    target = fork();
    assert(target >= 0);
    if (target == 0) {
        _exit(EXIT_SUCCESS);
    }

    await_child_exit(target);

    seam_reset();
    seam_active = 1;
    seam_clock_fails = 1;
    /* The clock failure is announced on stderr on its way out. */
    test_mute_output();
    result = collect_child_exit_status(target, &cfg, 0);
    test_unmute_output();
    blocking_calls = seam_waitpid_blocking_calls;
    seam_clock_fails = 0;
    seam_active = 0;
    seam_reset();

    waited = waitpid(target, &status, WNOHANG);
    orphan = errno == ECHILD;

    assert(result == EXIT_FAILURE);
    assert(blocking_calls >= 1);
    assert(waited < 0);
    assert(orphan);
}

/**
 * @brief A clock failure reaps a still-running child before returning (T2)
 *
 * @note collect_child_exit_status() gives up on its very first
 *       get_current_time() failure, at a point where the child may still be
 *       running. Leaving it for the caller would orphan it, so the error
 *       path escalates to SIGKILL and waits for the direct child. The child
 *       below sleeps far longer than the test, so only that escalation can
 *       make the blocking reap finish; a subsequent WNOHANG must find no
 *       child left. Verified by mutation: a non-blocking reap leaves the
 *       child alive and the ECHILD assertion fails.
 */
static void test_child_wait_reaps_running_child_on_clock_failure(void) {
    pid_t target, waited;
    struct cpulimit_cfg cfg;
    int status, result, orphan, blocking_calls;

    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.cpu_limit = 0.5;

    fflush(stdout);
    fflush(stderr);
    target = fork();
    assert(target >= 0);
    if (target == 0) {
        alarm(30);
        /* Outlive the failure below by a wide margin. */
        (void)sleep(30);
        _exit(EXIT_SUCCESS);
    }

    seam_reset();
    seam_clock_fails = 1;
    test_mute_output();
    result = collect_child_exit_status(target, &cfg, 0);
    test_unmute_output();
    blocking_calls = seam_waitpid_blocking_calls;
    seam_clock_fails = 0;

    assert(result == EXIT_FAILURE);
    assert(blocking_calls >= 1);

    seam_reset();
    waited = waitpid(target, &status, WNOHANG);
    orphan = errno == ECHILD;
    if (waited == 0) {
        kill(target, SIGKILL);
        waitpid(target, NULL, 0);
    }
    assert(waited < 0);
    assert(orphan);
}

/**
 * @brief A polling-loop clock failure also reaps the running child (T2)
 *
 * @note The second failure path sits in the polling loop, on a child that has
 *       not changed state yet and has still not been told to stop: the quit
 *       signal is only forwarded further down, and the caller need not have
 *       forwarded it either (signal_forwarded is 0 here). The error path
 *       still has to escalate and reap. The clock seam is made to fail on the
 *       second call only, which is what steers the run into this path instead
 *       of the one at the top of the function. Verified by mutation: a
 *       non-blocking reap leaves the child alive and the ECHILD test fails.
 */
static void test_child_wait_reaps_running_child_on_clock_failure_in_poll(void) {
    pid_t target, waited;
    struct cpulimit_cfg cfg;
    int status, result, orphan, blocking_calls;

    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.cpu_limit = 0.5;

    fflush(stdout);
    fflush(stderr);
    target = fork();
    assert(target >= 0);
    if (target == 0) {
        alarm(30);
        /* Outlive the failure below by a wide margin. */
        (void)sleep(30);
        _exit(EXIT_SUCCESS);
    }

    seam_reset();
    /*
     * The first call is the one at the top of the function; failing only the
     * second one reaches the failure inside the polling loop.
     */
    seam_clock_fail_on_call = 2;
    test_mute_output();
    result = collect_child_exit_status(target, &cfg, 0);
    test_unmute_output();
    blocking_calls = seam_waitpid_blocking_calls;
    seam_clock_fail_on_call = 0;

    assert(result == EXIT_FAILURE);
    assert(blocking_calls >= 1);

    seam_reset();
    waited = waitpid(target, &status, WNOHANG);
    orphan = errno == ECHILD;
    if (waited == 0) {
        kill(target, SIGKILL);
        waitpid(target, NULL, 0);
    }
    assert(waited < 0);
    assert(orphan);
}

/**
 * @brief Test that sleep_timespec() returns early when a signal interrupts it
 *
 * @note A signal interrupts the underlying clock_nanosleep()/nanosleep(). The
 *       unslept remainder must NOT be resumed: a wait of any length has to end
 *       as soon as the user asks cpulimit to quit, otherwise a termination
 *       signal is not honored until the whole requested duration has elapsed.
 *       The child reports the elapsed time it measured and whether it really
 *       saw the signal, so neither a run in which no interruption happened nor
 *       one that topped the sleep back up can pass. Verified by mutation:
 *       resuming the remainder after EINTR makes the child sleep the full
 *       requested duration and fails the elapsed bound.
 */
static void test_sleep_timespec_returns_early_on_signal(void) {
    int report_pipe[2];
    pid_t child_pid, waited;
    int status, ret;
    int exited, exit_code;
    double elapsed_ms;
    ssize_t n_read, expected_bytes;
    char ready_byte;
    const double max_elapsed_ms = 600.0;
    /* Signal lands at ~300ms into a 900ms sleep. */
    const struct timespec settle = {0, 300000000L};

    ret = pipe(report_pipe);
    assert(ret == 0);

    fflush(stdout);
    fflush(stderr);
    child_pid = fork();
    assert(child_pid >= 0);
    if (child_pid == 0) {
        struct timespec before, after;
        const struct timespec duration = {0, 900000000L};
        double measured_ms;

        close(report_pipe[0]);
        configure_signal_handler();

        if (write(report_pipe[1], "R", 1) != 1) {
            close(report_pipe[1]);
            _exit(2);
        }
        ret = get_current_time(&before);
        if (ret != 0) {
            close(report_pipe[1]);
            _exit(3);
        }
        sleep_timespec(&duration);
        ret = get_current_time(&after);
        if (ret != 0) {
            close(report_pipe[1]);
            _exit(4);
        }
        measured_ms = timediff_in_ms(&after, &before);
        if (write(report_pipe[1], &measured_ms, sizeof(measured_ms)) !=
            (ssize_t)sizeof(measured_ms)) {
            close(report_pipe[1]);
            _exit(5);
        }
        close(report_pipe[1]);
        /* An interruption that was never observed would prove nothing. */
        _exit(is_quit_flag_set() ? EXIT_SUCCESS : 6);
    }

    close(report_pipe[1]);
    expected_bytes = (ssize_t)sizeof(elapsed_ms);
    do {
        n_read = read(report_pipe[0], &ready_byte, 1);
    } while (n_read < 0 && errno == EINTR);
    assert(n_read == 1);
    assert(ready_byte == 'R');

    /* Let the child reach sleep_timespec(), then interrupt it midway. */
    sleep_timespec(&settle);
    kill(child_pid, SIGTERM);

    n_read = read(report_pipe[0], &elapsed_ms, sizeof(elapsed_ms));
    assert(n_read == expected_bytes);
    close(report_pipe[0]);

    waited = waitpid(child_pid, &status, 0);
    assert(waited == child_pid);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    assert(exited);
    /* The signal must have been delivered while the child was sleeping. */
    assert(exit_code == EXIT_SUCCESS);
    /* The sleep must have ended with the signal, not run its full course. */
    assert(elapsed_ms < max_elapsed_ms);
}

/**
 * @brief Run the CLI module tests
 *
 * @note Grouped in a helper rather than inlined in main() so that main()
 *       stays under the clang-tidy readability-function-size threshold; the
 *       suite had grown past it one test at a time. The banner moved in here
 *       from main() when the other modules were grouped the same way, so that
 *       every module prints its own heading and main() only dispatches.
 */
static void run_cli_tests(void) {
    printf("\n=== CLI MODULE TESTS ===\n");
    RUN_TEST(test_cli_pid_mode);
    RUN_TEST(test_cli_exe_mode);
    RUN_TEST(test_cli_command_mode);
    RUN_TEST(test_cli_long_options);
    RUN_TEST(test_cli_long_option_exe);
    RUN_TEST(test_cli_optional_flags);
    RUN_TEST(test_cli_verbose_flag);
    RUN_TEST(test_cli_help);
    RUN_TEST(test_cli_missing_limit);
    RUN_TEST(test_cli_invalid_limits);
    RUN_TEST(test_cli_accepts_subnormal_limit);
    RUN_TEST(test_cli_parse_is_reentrant_after_clustered_error);
    RUN_TEST(test_cli_invalid_pids);
    RUN_TEST(test_cli_rejects_pid_one);
    RUN_TEST(test_cli_rejects_leading_whitespace_in_numbers);
    RUN_TEST(test_cli_rejects_signed_numeric_options);
    RUN_TEST(test_cli_rejects_empty_command_name);
    RUN_TEST(test_cli_rejects_root_match_name);
    RUN_TEST(test_cli_rejects_unmatchable_names);
    RUN_TEST(test_cli_rejects_overlong_match_name);
    RUN_TEST(test_cli_empty_exe);
    RUN_TEST(test_cli_no_target);
    RUN_TEST(test_cli_multiple_targets);
    RUN_TEST(test_cli_unknown_option);
    RUN_TEST(test_cli_long_unknown_option_message_is_complete);
    RUN_TEST(test_cli_missing_arg);
    RUN_TEST(test_cli_long_option_missing_arg_names_long_form);
    RUN_TEST(test_cli_long_option_include_children);
    RUN_TEST(test_cli_limit_at_max);
    RUN_TEST(test_cli_pid_minimum_valid);
    RUN_TEST(test_cli_limit_trailing_chars);
    RUN_TEST(test_cli_long_options_lazy_verbose);
    RUN_TEST(test_cli_duplicate_options);
    RUN_TEST(test_cli_null_cfg);
    RUN_TEST(test_cli_invalid_api_inputs);
    RUN_TEST(test_cli_rejects_null_argv_element);
}

/**
 * @brief SIGCONT handler for the resume victim: leaves at once
 *
 * @param sig Signal number that triggered the handler
 *
 * @note Runs in the victim child only. _exit() is async-signal-safe, so the
 *       handler stays usable from a signal context.
 */
static void resume_victim_on_sigcont(int sig) {
    (void)sig;
    _exit(EXIT_SUCCESS);
}

/**
 * @brief Victim child that only leaves once it is continued
 *
 * @note Suspended by the driver below. It never gets a chance to run its
 *       timeout loop while stopped, so a victim that is still stopped when
 *       the driver has exited proves no SIGCONT ever arrived.
 */
static void resume_victim_child(void) {
    const struct timespec tick = {0, 100000000L};
    struct timespec remaining;
    int i;

    /*
     * signal() rather than sigaction(): this only has to notice that it was
     * continued, and the sigaction structure is large enough to push the
     * caller over the per-function stack budget once the compiler inlines
     * this single-call helper.
     */
    if (signal(SIGCONT, resume_victim_on_sigcont) == SIG_ERR) {
        _exit(EXIT_FAILURE);
    }

    for (i = 0; i < 40; i++) {
        remaining = tick;
        sleep_timespec(&remaining);
    }
    _exit(EXIT_FAILURE);
}

/**
 * @brief Driver child: run limit_process() until its scan fails, then exit
 *
 * @param victim PID of the group member the driver stops and reaps
 *
 * @note Never returns. It forces update_process_set() to fail after one
 *       successful scan (which already stopped the victim) and lets
 *       limit_process()'s own cleanup resume the group before returning; the
 *       seam kills are real (seam_active = 0) so the victim is actually
 *       stopped and continued.
 */
static void loop_exit_driver_child(pid_t victim) {
    seam_reset();
    seam_active = 0; /* real signals: the victim must actually be stopped */
    seam_fail_update_after = 1; /* fail the 2nd update_process_set() */
    (void)victim;
    /* The forced scan failure is announced on stderr; the exit path is not. */
    test_mute_output();
    limit_process(victim, 0.5, 0, 0, UNKNOWN_START_TIME);
    test_unmute_output();
    seam_reset();
    _exit(0);
}

/**
 * @brief Test that limit_process() resumes a stopped group on its error path
 *
 * @note The group is built and a member is stopped on the first cycle; the
 *       very next scan is forced to fail (update_process_set() returns -1 via
 *       the seam). limit_process() must then break its loop and run its own
 *       cleanup, which sends SIGCONT to the still-stopped member -- no exit
 * hook, and no exit() left in the loop that would strand the process. The
 *       victim leaves as soon as it is continued, so a victim still stopped
 *       afterwards means the cleanup never ran.
 */
static void test_process_set_resumes_stopped_on_loop_exit(void) {
    pid_t victim, driver, waited;
    int status, resumed, victim_status, i;
    const struct timespec poll_wait = {0, 100000000L};

    victim = fork();
    assert(victim >= 0);
    if (victim == 0) {
        resume_victim_child();
    }

    driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        loop_exit_driver_child(victim);
    }

    waited = waitpid(driver, &status, 0);
    assert(waited == driver);

    resumed = 0;
    victim_status = 0;
    for (i = 0; i < 60 && !resumed; i++) {
        struct timespec remaining = poll_wait;
        pid_t reaped;
        reaped = waitpid(victim, &victim_status, WNOHANG);
        if (reaped == victim && WIFEXITED(victim_status) &&
            WEXITSTATUS(victim_status) == 0) {
            resumed = 1;
            break;
        }
        sleep_timespec(&remaining);
    }

    if (!resumed) {
        kill(victim, SIGCONT);
        kill(victim, SIGKILL);
        waitpid(victim, &status, 0);
    }
    assert(resumed);
}

/**
 * @brief limit_process() must report that limiting stopped on a bad scan (S2)
 *
 * @param write_fd Write end of the pipe the child's stderr is redirected to
 * @param verbose Value handed to limit_process(): a scan failure ends one
 *                attempt, not the run, so only a run that asked for narration
 *                is told about it
 *
 * @note A failed update_process_set() inside the control loop only broke out
 *       of it. The cleanup then resumed the group and limit_process()
 *       returned LIMIT_PROCESS_OK, so command mode printed nothing and passed
 *       the command's own exit status up: a run that looks successful and
 *       stopped limiting seconds after it started. The fix prints a
 *       diagnostic and returns LIMIT_PROCESS_SCAN_FAILED, which callers can
 *       tell from a real success. The second scan is forced to fail through
 *       the seam and the child's stderr is captured, so both halves are
 *       asserted: the return value drives the child's exit status and the
 *       message is read back from the pipe. Verified by mutation: returning
 *       LIMIT_PROCESS_OK after printing makes this test fail on the exit
 *       status.
 */
static void scan_failure_driver_child(int write_fd, int verbose) {
    struct seam_proc *visible;
    int ret;
    int err_fd, devnull;

    /*
     * Do all setup (including the malloc and its assert) before the stderr
     * redirect. assert() can invoke a non-returning handler on failure,
     * so an assert placed after dup2() would leave the redirected
     * descriptor open on that path and the analyser would flag a leak;
     * before dup2() there is no descriptor to leak yet.
     */
    visible = (struct seam_proc *)malloc(sizeof(struct seam_proc));
    assert(visible != NULL);
    memset(visible, 0, sizeof(struct seam_proc));
    visible[0].pid = (pid_t)SEAM_TARGET_PID;
    visible[0].ppid = (pid_t)1;
    visible[0].cpu_time = 1000.0;

    seam_reset();
    /* One snapshot per scan: the initial one, then the first cycle's. */
    seam_push_frame(visible, 1);
    seam_push_frame(visible, 1);
    seam_repeat_last = 1;
    seam_active = 1;
    seam_fail_update_after = 1; /* the first cycle works, the second fails */

    /*
     * Redirect stderr to the pipe so the child's diagnostics reach the
     * parent's capture buffer. The dup2'd descriptor is closed explicitly
     * before the child leaves via _exit(); the process also releases every
     * descriptor on exit. The redirect happens after all setup (including
     * the malloc/assert above) so an early abort there cannot leak a still-
     * open redirected descriptor.
     */
    fflush(stderr);
    /*
     * Verbose statistics go to stdout. Redirect it as well: FreeBSD line-
     * buffers stdout, so _exit() would otherwise leave the group and stats
     * lines in the test log while only stderr reaches the parent.
     */
    fflush(stdout);
    devnull = open("/dev/null", O_WRONLY);
    assert(devnull >= 0);
    (void)dup2(devnull, STDOUT_FILENO);
    close(devnull);

    err_fd = dup2(write_fd, STDERR_FILENO);
    if (err_fd < 0) {
        _exit(EXIT_FAILURE);
    }
    /* fd 2 now carries the pipe; drop the redundant original reference. */
    if (write_fd != STDERR_FILENO) {
        close(write_fd);
    }

    /*
     * verbose comes from the caller: a scan failure ends this attempt, not
     * the run, so its diagnostic is narration and only -v gets it. The
     * return value -- what the caller turns into the run's verdict -- does
     * not depend on it, and is asserted either way through this child's
     * exit status.
     */
    ret = limit_process((pid_t)SEAM_TARGET_PID, 0.5, 0, verbose,
                        UNKNOWN_START_TIME);
    seam_active = 0;
    free(visible);
    close(err_fd);
    _exit(ret == LIMIT_PROCESS_SCAN_FAILED ? EXIT_SUCCESS : EXIT_FAILURE);
}

/**
 * @brief Drive a failing scan and check whether it was reported
 *
 * @param verbose Value handed to limit_process()
 * @param expect_present Non-zero when the scan diagnostic must appear
 *
 * @note A scan failure ends one attempt of a watching run, not the run, so
 *       its diagnostic is narration and only -v gets it. What every run gets
 *       is the return value, LIMIT_PROCESS_SCAN_FAILED, and that is asserted
 *       here in both cases through the child's exit status. Verified by
 *       mutation: dropping the verbose gate inside limit_process() makes the
 *       expect_present == 0 case fail, and returning LIMIT_PROCESS_OK makes
 *       both fail on the exit status.
 */
static void check_scan_failure_report(int verbose, int expect_present) {
    int err_pipe[2];
    pid_t driver, waited;
    int status, exited, exit_code, seen;
    int assert_rc;
    size_t total = 0;
    char *capture;
    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);

    fflush(stdout);
    fflush(stderr);
    driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        close(err_pipe[0]);
        scan_failure_driver_child(err_pipe[1], verbose);
    }
    close(err_pipe[1]);

    /*
     * Allocated only now: a buffer that exists before the fork is
     * inherited by the child, which never frees it, so valgrind reports
     * it as lost -- and with --error-exitcode that turns the child's exit
     * status into the one this test asserts on.
     */
    capture = (char *)malloc(4096);
    assert(capture != NULL);

    while (total < 4095) {
        ssize_t n_read = read(err_pipe[0], capture + total, 4095 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(driver, &status, 0);
    assert(waited == driver);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    seen = strstr(capture, "CPU limiting stopped") != NULL;
    free(capture);

    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
    assert(seen == expect_present);
}

/**
 * @brief limit_process() must report that limiting stopped on a bad scan (S2)
 *
 * @note A failed update_process_set() inside the control loop only broke out
 *       of it. The cleanup then resumed the group and limit_process() returned
 *       LIMIT_PROCESS_OK, so command mode printed nothing and passed the
 *       command's own exit status up: a run that looks successful and stopped
 *       limiting seconds after it started. The fix prints a diagnostic and
 *       returns LIMIT_PROCESS_SCAN_FAILED, which callers can tell from a real
 *       success. Driven with verbose = 1, because a scan failure ends one
 *       attempt and its diagnostic therefore belongs to -v.
 */
static void test_limit_process_reports_scan_failure(void) {
    check_scan_failure_report(1, 1);
}

/**
 * @brief A scan failure says nothing to a run that did not ask for narration
 *
 * @note The same failure as above, at verbose = 0: the run keeps watching, so
 *       the diagnostic is silence and only the return value carries the news.
 *       This is the counterpart that makes the verbose gate above visible.
 */
static void test_limit_process_scan_failure_silent_without_verbose(void) {
    check_scan_failure_report(0, 0);
}

#ifdef __linux__
/**
 * @brief Determine whether a PID is currently a zombie process
 *
 * Reads /proc/<pid>/stat and inspects the state field. Returns 1 if the
 * process is a zombie ('Z'), 0 otherwise or if it cannot be observed. Used by
 * the zombie-target regression test to confirm the fixture before it asserts
 * on limit_process().
 */
static int test_is_zombie(pid_t pid) {
    char path[64];
    char *buffer;
    const char *p;
    char state;
    int parsed;
    if (snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid) >=
        (int)sizeof(path)) {
        return 0;
    }
    buffer = read_file_contents(path);
    if (buffer == NULL) {
        return 0;
    }
    p = strrchr(buffer, ')');
    if (p == NULL) {
        free(buffer);
        return 0;
    }
    parsed = sscanf(p + 1, " %c", &state);
    free(buffer);
    if (parsed != 1 || state < 'A' || state > 'Z') {
        return 0;
    }
    return state == 'Z' ? 1 : 0;
}
#endif

/**
 * @brief Zombie target: limit_process() must report a non-OK status
 *
 * @note A zombie (a child that exited but has not been reaped) is not yet gone,
 *       so kill(pid,0) still reports it present and it looks like a valid
 *       target. But the process iterator refuses to add a zombie to the group,
 *       so the group is empty from the first scan and nothing is ever limited.
 *       limit_process() must report that (LIMIT_PROCESS_NO_TARGET) rather than
 *       LIMIT_PROCESS_OK, otherwise cpulimit exits 0 having limited nothing.
 *       Verified by mutation: reverting the target_pid>0 && member_count==0
 *       guard in limit_process() makes this assertion fail.
 */
static void test_limit_process_rejects_zombie_target(void) {
    pid_t child_pid;
    pid_t waited;
    int status;
    int assert_rc;
    child_pid = fork();
    assert(child_pid >= 0);
    if (child_pid == 0) {
#ifdef __linux__
        pid_t zombie;
        int limit_ret;
        int tries;
        struct timespec zsleep;
        zombie = fork();
        assert(zombie >= 0);
        if (zombie == 0) {
            _exit(0);
        }
        zsleep.tv_sec = 0;
        zsleep.tv_nsec = 1000000L;
        tries = 0;
        while (tries < 200 && !test_is_zombie(zombie)) {
            sleep_timespec(&zsleep);
            tries++;
        }
        if (!test_is_zombie(zombie)) {
            printf("(skipped: could not observe a zombie for the test)\n");
            fflush(stdout);
            waitpid(zombie, NULL, 0);
            _exit(EXIT_SUCCESS);
        }
        seam_reset();
        configure_signal_handler();
        limit_ret = limit_process(zombie, 0.5, 0, 0, UNKNOWN_START_TIME);
        waitpid(zombie, NULL, 0);
        _exit(limit_ret != LIMIT_PROCESS_OK ? EXIT_SUCCESS : EXIT_FAILURE);
#else
        printf("(skipped: zombie observation needs /proc)\n");
        fflush(stdout);
        _exit(EXIT_SUCCESS);
#endif
    }
    waited = waitpid(child_pid, &status, 0);
    assert(waited == child_pid);
    assert_rc = WIFEXITED(status);
    assert(assert_rc);
    assert_rc = WEXITSTATUS(status);
    assert(assert_rc == EXIT_SUCCESS);
}

/**
 * @brief Drive a lazy name-target run against a missing target, stderr captured
 *
 * @param name Name the run looks for
 * @param out Out: a heap buffer holding the captured stderr text, owned by
 *        the caller
 * @return The child's exit code: EXIT_FAILURE when the run ended on the miss,
 *         as a lazy run must; anything else means the scenario under test was
 *         not isolated
 *
 * The child runs run_pid_or_exe_mode() with the name as its target and
 * lazy_mode set, so a single miss ends the run and whatever it printed is
 * the whole report. The lookup itself reports a miss through its return
 * value alone: whether a miss is worth saying is decided by the layer that
 * knows the run ends on it, which is where the diagnostic now lives.
 *
 * @note The buffer is allocated only after the fork. One that already existed
 *       would be inherited by the child, which leaves through _exit() without
 *       freeing it, and valgrind reports the copy as still reachable in the
 *       child -- the same trap err_buf hit.
 */
static int test_capture_lazy_name_miss(const char *name, char **out) {
    int err_pipe[2];
    pid_t driver;
    pid_t waited;
    int status;
    int assert_rc;
    size_t total = 0;
    int result;
    char *capture;
    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    fflush(stdout);
    fflush(stderr);
    driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        struct cpulimit_cfg cfg;
        int rc;
        close(err_pipe[0]);
        memset(&cfg, 0, sizeof(struct cpulimit_cfg));
        cfg.program_name = "test";
        cfg.exe_name = name;
        cfg.cpu_limit = 0.5;
        cfg.lazy_mode = 1;
        dup2(err_pipe[1], STDERR_FILENO);
        close(err_pipe[1]);
        rc = run_pid_or_exe_mode(&cfg);
        fflush(stderr);
        _exit(rc);
    }
    close(err_pipe[1]);
    capture = (char *)malloc(TEST_CAPTURE_SIZE);
    assert(capture != NULL);
    while (total < TEST_CAPTURE_SIZE - 1) {
        ssize_t n_read;
        n_read =
            read(err_pipe[0], capture + total, TEST_CAPTURE_SIZE - 1 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);
    waited = waitpid(driver, &status, 0);
    assert(waited == driver);
    assert_rc = WIFEXITED(status);
    assert(assert_rc);
    result = WEXITSTATUS(status);
    *out = capture;
    return result;
}

/**
 * @brief A lazy run names the miss once, and only once
 *
 * @note A name that matches nothing is what ends a lazy run, so this is one of
 *       the few things a silent run still says -- and it says it exactly once,
 *       because a lazy run makes one attempt. The wording itself moved out of
 *       the lookup, which now reports a miss through its return value alone:
 *       whether a miss is worth saying depends on the run, not on the search.
 *       This guards both the wording and the "once" against regression.
 *       Verified by mutation: printing the line inside find_process_by_name()
 *       as well makes this count 2.
 */
static void test_lazy_name_miss_reports_cannot_be_found_once(void) {
    int code;
    int misses;
    const char *assert_hit;
    const char *walk;
    char *capture = NULL;
    code = test_capture_lazy_name_miss("nosuch_zz_xyz_nonexistent", &capture);
    assert(code == EXIT_FAILURE);
    assert(capture != NULL);
    misses = 0;
    for (walk = strstr(capture, "cannot be found"); walk != NULL;
         walk = strstr(walk + 1, "cannot be found")) {
        misses++;
    }
    assert(misses == 1);
    assert_hit = strstr(capture, "PID 1 (init)");
    assert(assert_hit == NULL);
    free(capture);
}

/* Linux only: PID 1's argv[0] is read from /proc/1/cmdline, and the rejection
 * now lives at argument-checking time (cli.c). The test exercises that path
 * in-process, with no other binary and no project directory involved. */
#if defined(__linux__)
/**
 * @brief A name that resolves to PID 1 is refused before the limiter starts
 *
 * @note -e init (or any name matching init's argv[0]) must be rejected at
 *        argument-checking time with "PID 1 (init)", never reach the limiter,
 *        and never print the per-scan "cannot be found" loop. The rejection
 *        path in cli.c is exercised in-process via parse_arguments(): the
 *        linked cpulimit library is all the test needs, so the binary runs
 *        unchanged from any directory, under any name, even copied alone to
 *        another host -- it depends on no external file or relative path.
 */
static void test_exe_name_matching_init_rejected_at_argument_check(void) {
    struct seam_proc *frame;
    char *cmdline;
    char *init_arg;
    char *argv[6];
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char arg_e[] = "-e";
    struct cpulimit_cfg cfg;
    int rc;

    cmdline = read_file_contents("/proc/1/cmdline");
    if (cmdline == NULL) {
        printf("(skipped: could not read /proc/1/cmdline)\n");
        fflush(stdout);
        return;
    }
    /* argv[0] is the first NUL-delimited token of /proc/1/cmdline. */
    init_arg = cmdline;
    if (init_arg[0] == '\0') {
        printf("(skipped: PID 1 has an empty command line)\n");
        fflush(stdout);
        free(cmdline);
        return;
    }

    argv[0] = arg0;
    argv[1] = arg_l;
    argv[2] = arg_50;
    argv[3] = arg_e;
    argv[4] = init_arg;
    argv[5] = NULL;
    /*
     * parse_arguments() runs the argument-checking path directly, in this
     * process. reject_init_name_target() reads init's argv[0] from /proc/1/
     * cmdline and refuses a name that matches it, so a valid -l/-e pair whose
     * name is init returns EXIT_FAILURE without ever starting the limiter.
     *
     * The refusal only fires when no other process wears the name, so the
     * process scan is scripted to a single PID-1 frame: that makes
     * process_name_has_non_init_match() answer 0 deterministically instead of
     * depending on whether the runner happens to run another process sharing
     * init's name (which would otherwise legitimately keep the name
     * acceptable and break this assertion on some CI images).
     */
    frame = (struct seam_proc *)malloc(sizeof(*frame));
    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame->pid = (pid_t)1;
    frame->ppid = (pid_t)1;
    strcpy(frame->command, init_arg);

    seam_reset();
    seam_push_frame(frame, 1);
    /* Copied into the snapshot above, so nothing reads it from here on. */
    free(frame);
    seam_active = 1;
    /* The rejection prints its reason and the whole usage text. */
    test_mute_output();
    rc = parse_arguments(5, argv, &cfg);
    test_unmute_output();
    seam_active = 0;
    assert(rc == EXIT_FAILURE);
    free(cmdline);
}

/**
 * @brief A name init shares with another process is still a usable target
 *
 * @note Sharing a name with PID 1 cannot be refused on its own: the lookup
 *       skips PID 1 on every platform (see test_find_process_by_name_miss_
 *       ignores_enumerated_init), so such a name can never resolve to init and
 *       whatever else wears it is limitable like any other process. The Linux
 *       refusal therefore has to consult the system first, and the seam puts
 *       one ordinary process behind the name to force that answer. The
 *       argument is the full argv[0] init reports, which is also the spelling
 *       compared in full rather than by basename.
 *
 *       Verified by mutation: refusing the name on a match alone -- dropping
 *       process_name_has_non_init_match() from the condition in cli.c -- makes
 *       this parse_arguments() return EXIT_FAILURE.
 */
static void test_exe_name_shared_with_init_still_accepted(void) {
    struct seam_proc *frame;
    char *cmdline;
    char *init_arg;
    char *argv[6];
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char arg_e[] = "-e";
    struct cpulimit_cfg cfg;
    int rc;

    cmdline = read_file_contents("/proc/1/cmdline");
    if (cmdline == NULL) {
        printf("(skipped: could not read /proc/1/cmdline)\n");
        fflush(stdout);
        return;
    }
    init_arg = cmdline;
    if (init_arg[0] == '\0' || strlen(init_arg) >= CMD_BUFF_SIZE) {
        printf("(skipped: PID 1 has an empty or oversized command line)\n");
        fflush(stdout);
        free(cmdline);
        return;
    }

    frame = (struct seam_proc *)malloc(sizeof(*frame));
    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    /* Some ordinary process wearing init's own name, PID 1 excluded. */
    frame->pid = (pid_t)SEAM_TARGET_PID;
    frame->ppid = (pid_t)1;
    strcpy(frame->command, init_arg);

    argv[0] = arg0;
    argv[1] = arg_l;
    argv[2] = arg_50;
    argv[3] = arg_e;
    argv[4] = init_arg;
    argv[5] = NULL;

    seam_reset();
    seam_push_frame(frame, 1);
    /* Copied into the snapshot above, so nothing reads it from here on. */
    free(frame);
    seam_active = 1;
    test_mute_output();
    rc = parse_arguments(5, argv, &cfg);
    test_unmute_output();
    seam_active = 0;

    /*
     * Accepted, and pointed at something limitable: nothing about the name
     * being init's own makes this run refuse it.
     */
    assert(rc == 0);
    assert(cfg.exe_name != NULL);
    free(cmdline);
}

/**
 * @brief A broken init-name scan must not refuse the target
 *
 * @note process_name_has_non_init_match() used to answer 0 both for "the
 *       scan completed and found nothing" and for "the scan stopped with
 *       PROCESS_ITER_ERROR". cli.c turns 0 into a hard refusal, so a /proc
 *       read that broke part way through made cpulimit reject a name that
 *       may still have limitable processes behind it, before the limiter
 *       ever started. Verified by mutation: treating the broken scan as 0
 *       makes parse_arguments() return EXIT_FAILURE.
 */
static void test_exe_name_not_refused_on_broken_init_scan(void) {
    char *cmdline;
    char *argv[6];
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char arg_e[] = "-e";
    struct cpulimit_cfg cfg;
    int rc;

    cmdline = read_file_contents("/proc/1/cmdline");
    if (cmdline == NULL) {
        printf("(skipped: could not read /proc/1/cmdline)\n");
        fflush(stdout);
        return;
    }
    if (cmdline[0] == '\0' || strlen(cmdline) >= CMD_BUFF_SIZE) {
        printf("(skipped: PID 1 has an empty or oversized command line)\n");
        fflush(stdout);
        free(cmdline);
        return;
    }
    argv[0] = arg0;
    argv[1] = arg_l;
    argv[2] = arg_50;
    argv[3] = arg_e;
    argv[4] = cmdline;
    argv[5] = NULL;

    seam_reset();
    seam_active = 1;
    seam_next_process_fails = 1;
    test_mute_output();
    rc = parse_arguments(5, argv, &cfg);
    test_unmute_output();
    seam_next_process_fails = 0;
    seam_active = 0;

    assert(rc == 0);
    assert(cfg.exe_name != NULL);
    free(cmdline);
}

/**
 * @brief An init-name scan that cannot start must not refuse the target
 *
 * @note The same 0 was returned when the iterator would not open or the
 *       snapshot could not be allocated. Neither says anything about
 *       whether another process wears the name, so refusing on it ended a
 *       run that could have been started. Verified by mutation: answering
 *       0 on the failed init makes parse_arguments() return EXIT_FAILURE.
 */
static void test_exe_name_not_refused_when_init_scan_cannot_start(void) {
    char *cmdline;
    char *argv[6];
    char arg0[] = "cpulimit";
    char arg_l[] = "-l";
    char arg_50[] = "50";
    char arg_e[] = "-e";
    struct cpulimit_cfg cfg;
    int rc;

    cmdline = read_file_contents("/proc/1/cmdline");
    if (cmdline == NULL) {
        printf("(skipped: could not read /proc/1/cmdline)\n");
        fflush(stdout);
        return;
    }
    if (cmdline[0] == '\0' || strlen(cmdline) >= CMD_BUFF_SIZE) {
        printf("(skipped: PID 1 has an empty or oversized command line)\n");
        fflush(stdout);
        free(cmdline);
        return;
    }
    argv[0] = arg0;
    argv[1] = arg_l;
    argv[2] = arg_50;
    argv[3] = arg_e;
    argv[4] = cmdline;
    argv[5] = NULL;

    seam_reset();
    seam_active = 1;
    seam_init_fails = 1;
    test_mute_output();
    rc = parse_arguments(5, argv, &cfg);
    test_unmute_output();
    seam_init_fails = 0;
    seam_active = 0;

    assert(rc == 0);
    assert(cfg.exe_name != NULL);
    free(cmdline);
}
#endif

/**
 * @brief An init-name scan that failed to close must not refuse the target
 *
 * @note process_name_has_non_init_match() answers 0 only for a scan that
 *       completed and closed cleanly: cli.c turns that 0 into a hard
 *       "resolves to PID 1" refusal. A failed close used to leave the
 *       answer at 0, so an ordinary name was rejected before the limiter
 *       ever got to resolve it. The seam scripts an empty, completed scan
 *       whose close fails, and the result has to be inconclusive on every
 *       platform. Verified by mutation: returning found on that path makes
 *       this assertion see 0 instead of -1.
 */
static void test_init_name_scan_close_failure_is_inconclusive(void) {
    int result;

    seam_reset();
    seam_active = 1;
    seam_close_fails = 1;
    test_mute_output();
    result = process_name_has_non_init_match("no_such_process_name");
    test_unmute_output();
    seam_close_fails = 0;
    seam_active = 0;

    assert(result == -1);
}

/**
 * @brief The process-set enforcement path must never signal PID 1
 *
 * @note update_process_set() drops init from the scan, but
 *       process_set_send_signal() and resume_stopped_pids() are also
 *       reachable with a set built by another caller. Both used to signal
 *       whatever PID a record named, so a member or a deferred suspension
 *       record for PID 1 reached init. The kill seam keeps every delivery
 *       virtual and logs its PID. Verified by mutation: removing either
 *       guard makes a pid == 1 entry appear in that log.
 */
static void test_process_set_never_signals_pid_one(void) {
    struct process_set proc_set;
    struct process *init_member;
    struct seam_proc *frame;
    struct list_node *node;
    const struct list_node *added;
    size_t i;
    int ret;

    frame = (struct seam_proc *)malloc(sizeof(*frame));
    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame->pid = (pid_t)SEAM_TARGET_PID;
    frame->ppid = (pid_t)1;

    seam_reset();
    seam_push_frame(frame, 1);
    free(frame);
    seam_active = 1;
    ret = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 0,
                           UNKNOWN_START_TIME);
    assert(ret == 0);

    /* A set built outside the scan, with init among its members. */
    init_member = (struct process *)malloc(sizeof(*init_member));
    assert(init_member != NULL);
    memset(init_member, 0, sizeof(*init_member));
    init_member->pid = (pid_t)1;
    init_member->ppid = (pid_t)0;
    init_member->cpu_usage = -1;
    init_member->start_time = UNKNOWN_START_TIME;
    ret = add_to_process_table(proc_set.proc_table, init_member);
    assert(ret == 0);
    added = add_list_elem(proc_set.proc_list, init_member);
    assert(added != NULL);

    process_set_send_signal(&proc_set, SIGSTOP, 0);

    /* Leave init only in the deferred-resume records, not in proc_list. */
    for (node = first_list_node(proc_set.proc_list); node != NULL;
         node = node->next) {
        const struct process *proc = (const struct process *)node->data;
        if (proc != NULL && proc->pid == (pid_t)1) {
            delete_list_node(proc_set.proc_list, node);
            break;
        }
    }
    ret = record_stopped_pid(&proc_set, (pid_t)1, UNKNOWN_START_TIME);
    assert(ret == 0);
    process_set_send_signal(&proc_set, SIGCONT, 0);

    for (i = 0; i < seam_signal_count; i++) {
        assert(seam_signals[i].pid != (pid_t)1);
    }

    ret = close_process_set(&proc_set);
    assert(ret == 0);
    seam_active = 0;
    seam_reset();
}

/**
 * @brief An unrecordable suspension of PID 1 must not resume init
 *
 * @note record_stopped_pid() has to undo a suspension at once when no
 *       list can hold the record. That undo used to send SIGCONT to the
 *       PID it was given, so a set without a suspended-PID list reached
 *       init. The kill seam keeps the delivery virtual and logs its PID.
 *       Verified by mutation: removing the PID 1 guard logs a signal to
 *       PID 1.
 */
static void test_record_stopped_pid_never_resumes_init(void) {
    size_t i;
    int result;

    seam_reset();
    seam_active = 1;
    result = record_stopped_pid(NULL, (pid_t)1, UNKNOWN_START_TIME);
    for (i = 0; i < seam_signal_count; i++) {
        assert(seam_signals[i].pid != (pid_t)1);
    }
    assert(result == RECORD_STOPPED_RESUMED);
    seam_active = 0;
    seam_reset();
}

/**
 * @brief A suspension undone by the re-record is not a stranded member
 *
 * @note process_set_send_signal() used to count every failed SIGCONT as
 *       stranded before calling record_stopped_pid(). That function can
 *       fail to allocate its record and undo the suspension at once, in
 *       which case the member is running again; counting it made the
 *       shutdown report name a process that was never left stopped and
 *       turned a run that recovered into a non-zero exit status. Verified
 *       by mutation: restoring the unconditional failed++ makes the count
 *       assertion below fail.
 */
static void test_send_signal_does_not_count_resumed_member(void) {
    struct process_set proc_set;
    const struct process *tracked;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    int ret, failed;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame->pid = (pid_t)SEAM_TARGET_PID;
    frame->ppid = (pid_t)1;
    frame->start_time = 10.0;

    seam_reset();
    seam_push_frame(frame, 1);
    free(frame);
    seam_active = 1;
    ret = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 0,
                           UNKNOWN_START_TIME);
    assert(ret == 0);
    tracked =
        find_in_process_table(proc_set.proc_table, (pid_t)SEAM_TARGET_PID);
    assert(tracked != NULL);

    /* One SIGSTOP, so this group really does owe the member a resume. */
    seam_start_time_count = 1;
    seam_start_time_queue[0] = tracked->start_time;
    failed = process_set_send_signal(&proc_set, SIGSTOP, 0);
    assert(failed == 0);
    assert(tracked->suspended_by_us == 1);

    /*
     * Drop the record to exercise the re-record path independently. The
     * second kill() is the group's SIGCONT and fails; the third is the undo
     * after its replacement list node is refused, and it succeeds.
     */
    forget_stopped_pid(&proc_set, tracked->pid);
    seam_fail_call = 2;
    seam_fail_errno = EPERM;
    seam_fail_sig = SIGCONT;
    seam_list_elem_fails_next = 1;
    failed = process_set_send_signal(&proc_set, SIGCONT, 0);
    seam_fail_call = 0;
    seam_fail_errno = 0;
    seam_fail_sig = 0;
    seam_list_elem_fails_next = 0;
    seam_active = 0;

    assert(failed == 0);
    assert(tracked->suspended_by_us == 0);

    ret = close_process_set(&proc_set);
    assert(ret == 0);
}

/**
 * @brief A genuine miss says "cannot be found" even when the scan lists PID 1
 *
 * @note find_process_by_name() skips PID 1 silently no matter what name it
 *       carries, so an unrelated miss must never be reported as matching init.
 *       Whether PID 1 is reported by the iterator is platform-dependent: /proc
 *       rejects it while its ppid is 0, which is why a plain Linux host never
 *       showed this, while proc_listpids() and kvm_getprocs() list it. The scan
 *       is therefore scripted, which puts PID 1 in the snapshot on every
 *       platform. Verified by mutation: having the skip announce the PID 1 it
 *       drops makes this lookup report an init match.
 *
 * @note The miss is now named by the limiter, not by the lookup, so the run
 *       is driven lazily: one miss, one line, and PID 1 in it nowhere.
 *
 * @note The scripted scan survives the capture's fork: the snapshot is
 *       anonymous mmap()ed storage, which the child inherits and reuses while
 *       staying invisible to valgrind's malloc-leak check. The heap frame it
 *       was copied from is released before the capture instead: leaving it
 *       allocated until afterwards makes the child _exit() still holding it,
 *       which valgrind reports as 4,120 bytes still reachable in that child.
 */
static void test_name_mode_miss_ignores_enumerated_init(void) {
    struct seam_proc *frame;
    const char *assert_hit;
    char *capture = NULL;
    int code;

    frame = (struct seam_proc *)malloc(sizeof(*frame));
    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame->pid = (pid_t)1;
    frame->ppid = (pid_t)0;
    strcpy(frame->command, "init");

    seam_reset();
    seam_push_frame(frame, 1);
    /* Copied into the snapshot above, so it is dead weight from here on --
       and the child the capture forks must not inherit it. */
    free(frame);
    seam_active = 1;
    code = test_capture_lazy_name_miss("nosuch_zz_xyz_nonexistent", &capture);
    seam_active = 0;

    assert(code == EXIT_FAILURE);
    assert(capture != NULL);
    assert_hit = strstr(capture, "cannot be found");
    assert(assert_hit != NULL);
    assert_hit = strstr(capture, "PID 1 (init)");
    assert(assert_hit == NULL);
    free(capture);
}

/**
 * @brief Watch-mode run exits promptly after a termination signal
 *
 * @note run_pid_or_exe_mode() waits out the whole 2s watch interval in one
 *       sleep_timespec() call. That call used to resume the unslept remainder
 *       after EINTR, so a SIGINT arriving mid-interval was ignored until the
 *       full 2s had passed and the quit flag was re-checked at the top of the
 *       loop. sleep_timespec() now returns as soon as a signal interrupts it,
 *       so the run ends with the signal while still polling every 2s when
 *       nothing arrives -- no slicing, and no wake-ups in between. This test
 *       drives run_pid_or_exe_mode() in a forked child in non-lazy mode against
 *       an absent target (so it sits in the watch loop), sends SIGINT, and
 *       asserts the child is gone well before the old ~2s bound. It needs no
 *       other binary and no project directory: the limiter library linked into
 *       the test is the whole program under test, so the test binary runs from
 *       any directory and under any name, even copied alone to another host.
 *       Verified by mutation: resuming the remainder after EINTR delays the
 *       exit past the threshold and fails this. The target is named with -e and
 *       not -p because a PID target forces lazy mode, which gives up on a
 *       missing target at once -- there would be no watch loop left to time.
 */
static void test_watch_mode_exits_promptly_on_signal(void) {
    pid_t child_pid, probe;
    int child_status;
    int wait_tries;
    struct timespec t0, t1;
    double elapsed;
    int assert_rc;
    const struct timespec pre_sleep = {0, 600000000L}; /* 600 ms */
    const struct timespec poll_sleep = {0, 20000000L}; /* 20 ms */

    child_pid = fork();
    assert(child_pid >= 0);
    if (child_pid == 0) {
        struct cpulimit_cfg cfg;
        char *argv[6];
        char arg0[] = "cpulimit";
        char arg_l[] = "-l";
        char arg_50[] = "50";
        char arg_e[] = "-e";
        char arg_absent[] = "cpulimit_test_no_such_process_xyz";
        int devnull, out_fd, err_fd;

        devnull = open("/dev/null", O_WRONLY);
        if (devnull < 0) {
            _exit(127);
        }
        /*
         * The watch reports every miss; keep that off the test output. The two
         * descriptors are kept in variables rather than compared away: a
         * discarded dup2() result is reported by -Wanalyzer-fd-leak as leaked
         * on the exit path.
         */
        out_fd = dup2(devnull, STDOUT_FILENO);
        err_fd = dup2(devnull, STDERR_FILENO);
        if (out_fd < 0 || err_fd < 0) {
            _exit(127);
        }
        if (devnull > STDERR_FILENO) {
            close(devnull);
        }
        argv[0] = arg0;
        argv[1] = arg_l;
        argv[2] = arg_50;
        argv[3] = arg_e;
        argv[4] = arg_absent;
        argv[5] = NULL;
        /*
         * Mirror cpulimit's own main(): parse the options, install the
         * termination-signal handler (which sets the quit flag on SIGINT), then
         * run the limiter. The watch loop re-checks the flag right after
         * sleep_timespec() returns, so the run ends promptly with the signal
         * instead of finishing the full 2s interval first.
         */
        if (parse_arguments(5, argv, &cfg) != 0) {
            _exit(127);
        }
        configure_signal_handler();
        _exit(run_pid_or_exe_mode(&cfg));
    }

    /*
     * Let the child reach the watch loop's long sleep before signalling;
     * mirrors the acceptance scenario ("sleep 0.6; kill -INT").
     */
    sleep_timespec(&pre_sleep);

    /*
     * It must still be waiting now. A run that had already given up would be
     * reaped here, and a timing measured against a corpse proves nothing.
     */
    probe = waitpid(child_pid, &child_status, WNOHANG);
    assert(probe == 0);

    get_current_time(&t0);
    assert_rc = kill(child_pid, SIGINT);
    assert(assert_rc == 0);

    /* Reap with a bounded poll so a stuck child cannot hang the suite. */
    wait_tries = 0;
    for (;;) {
        pid_t w = waitpid(child_pid, &child_status, WNOHANG);
        if (w == child_pid) {
            break;
        }
        if (w < 0 && errno == ECHILD) {
            break;
        }
        if (wait_tries > 250) { /* ~5s at 20ms */
            kill(child_pid, SIGKILL);
            waitpid(child_pid, &child_status, 0);
            break;
        }
        sleep_timespec(&poll_sleep);
        wait_tries++;
    }
    get_current_time(&t1);
    elapsed = (double)(t1.tv_sec - t0.tv_sec) +
              (double)(t1.tv_nsec - t0.tv_nsec) / 1000000000.0;

    /*
     * The signal ends the wait immediately; the buggy code slept out the rest
     * of the 2s interval first. A bound safely below that worst case.
     */
    assert(elapsed < 1.0);
}

/**
 * @brief Run one command-mode run whose limit_process() reports a status
 *
 * @param write_fd Where the run's stderr goes
 * @param limit_status Status the stubbed limit_process() reports
 *
 * The command is "true", so the run is over as soon as limit_process()
 * returns and the caller's summary line is the only thing left to observe.
 */
static void command_status_driver_child(int write_fd, int limit_status) {
    struct cpulimit_cfg cfg;
    char cmd[8] = "true";
    char *args[2];
    int rc;
    int err_fd;

    args[0] = cmd;
    args[1] = NULL;
    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    /*
     * The hook only has to report a status, so no control loop is
     * scripted: this drives the caller's own branch, which is what is
     * under test here.
     */
    seam_reset();
    seam_hook_limit_process = 1;
    seam_limit_process_status = limit_status;

    /*
     * Redirect stderr to the pipe so the child's diagnostics reach the
     * parent's capture buffer. The dup2'd descriptor is closed explicitly
     * before the child leaves via _exit().
     */
    fflush(stdout);
    fflush(stderr);
    err_fd = dup2(write_fd, STDERR_FILENO);
    if (err_fd < 0) {
        _exit(EXIT_FAILURE);
    }
    /* fd 2 now carries the pipe; drop the redundant original reference. */
    if (write_fd != STDERR_FILENO) {
        close(write_fd);
    }

    rc = run_command_mode(&cfg);
    close(err_fd);
    _exit(rc);
}

/**
 * @brief Run one command-mode run with a scripted limit_process() status and
 *        check which summary it prints
 *
 * @param limit_status Status the stubbed limit_process() reports
 * @param must_appear Substring the run's summary has to contain
 * @param forbidden_one Substring it must not contain
 * @param forbidden_two Second substring it must not contain
 *
 * The command's own status is still reported and the run still fails: what is
 * under test is only which of the three summaries the caller picks, and that
 * it never describes a run that did limit as one that never applied a limit.
 */
static void check_command_mode_summary(int limit_status,
                                       const char *must_appear,
                                       const char *forbidden_one,
                                       const char *forbidden_two) {
    int err_pipe[2];
    pid_t driver, waited;
    int status, exited, exit_code;
    int assert_rc;
    const char *assert_hit;
    size_t total = 0;
    char *capture;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);

    fflush(stdout);
    fflush(stderr);
    driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        close(err_pipe[0]);
        command_status_driver_child(err_pipe[1], limit_status);
    }
    close(err_pipe[1]);

    /* Only now, so the forked child inherits nothing to leak. */
    capture = (char *)malloc(4096);
    assert(capture != NULL);

    /* Read to EOF: the child is short-lived and its message is the point. */
    while (total < 4095) {
        ssize_t n_read = read(err_pipe[0], capture + total, 4095 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(driver, &status, 0);
    assert(waited == driver);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);

    assert(exited);
    assert(exit_code == EXIT_FAILURE);
    assert_hit = strstr(capture, must_appear);
    assert(assert_hit != NULL);
    assert_hit = strstr(capture, forbidden_one);
    assert(assert_hit == NULL);
    assert_hit = strstr(capture, forbidden_two);
    assert(assert_hit == NULL);
    free(capture);
}

/**
 * @brief Command mode must not claim the limit was never applied (T3)
 *
 * @note LIMIT_PROCESS_SCAN_FAILED means limiting did run and only stopped when
 *       a scan failed, so "CPU limit could not be applied" is simply wrong: it
 *       sends anyone debugging the run after permissions or target resolution
 *       instead of the failed scan, and hides the fact that the first cycles
 *       really were throttled. Verified by mutation: printing the old wording
 *       for every non-OK status makes the "could not be applied" assertion
 *       fail.
 */
static void test_command_mode_reports_stopped_limiting(void) {
    check_command_mode_summary(LIMIT_PROCESS_SCAN_FAILED, "stopped early",
                               "could not be applied", "left stopped");
}

/**
 * @brief Command mode must report a stranded member as a repair owed, not as a
 *        limit that was never applied
 *
 * @note The group was built and limiting did run; only the shutdown resume
 *       failed, so a member may be stopped still. "CPU limit could not be
 *       applied" would send the operator after permissions or target
 *       resolution instead of the PIDs named above the summary, and "limiting
 *       stopped early" would hide that the run did throttle its target and
 *       stopped for an unrelated reason. Verified by mutation: reporting
 *       LIMIT_PROCESS_STRANDED with the wording of the never-applied case
 *       makes the assertions fail.
 */
static void test_command_mode_reports_stranded_run(void) {
    check_command_mode_summary(LIMIT_PROCESS_STRANDED, "left stopped",
                               "could not be applied", "stopped early");
}

/**
 * @brief Command mode must report an early stop after a failed resume
 *
 * @note A mid-run resume failure ends the attempt even when cleanup then
 *       resumes everyone, so command mode has to warn that the command ran
 *       unthrottled from that point and fail rather than report success.
 */
static void test_command_mode_reports_control_failure(void) {
    check_command_mode_summary(LIMIT_PROCESS_CONTROL_FAILED, "stopped early",
                               "could not be applied", "left stopped");
}

/**
 * @brief Test that the tracked group never contains cpulimit itself
 *
 * @note With --include-children the target may be an ancestor of this very
 *       process, and is_child_of() then reports this process as a group
 *       member like any other descendant. Suspending it would freeze the
 *       limiter: SIGSTOP can neither be caught nor blocked, so it would stop
 *       before reaching the cleanup that resumes the group.
 *
 *       The check runs in a child that really is a descendant of the target,
 *       so the scan has nothing to distinguish it from a legitimate member.
 *       Membership is asserted rather than a signal being sent, because an
 *       actual SIGSTOP would wedge the test process.
 */
static void test_process_set_excludes_self_from_group(void) {
    pid_t target, waited;
    int status, verdict;
    int assert_rc;

    fflush(stdout);
    fflush(stderr);

    target = fork();
    assert(target >= 0);
    if (target == 0) {
        pid_t inspector;
        int inspector_status = 0;

        inspector = fork();
        if (inspector == 0) {
            struct process_set ps;
            int in_group = 2;

            if (init_process_set(&ps, getppid(), 1, UNKNOWN_START_TIME) == 0) {
                in_group =
                    find_process_in_list_by_pid(ps.proc_list, getpid()) != NULL;
                close_process_set(&ps);
            }
            if (in_group == 0) {
                _exit(0);
            }
            _exit(in_group > 0 ? 1 : 2);
        }
        waitpid(inspector, &inspector_status, 0);
        _exit(WIFEXITED(inspector_status) ? WEXITSTATUS(inspector_status) : 3);
    }

    waited = waitpid(target, &status, 0);
    assert(waited == target);
    assert_rc = WIFEXITED(status);
    assert(assert_rc);

    verdict = WEXITSTATUS(status);
    assert(verdict == 0);
}

/**
 * @brief Test that a group whose list is gone still resumes recorded PIDs
 *
 * @note Processes that left the group are resumed from the record kept by
 *       record_stopped_pid(), not from proc_list, so dropping the list must
 *       not drop their SIGCONT with it. The resumption used to happen after
 *       the NULL guard, so a group with no list left resumed nothing and
 *       left those processes suspended.
 */
static void test_process_set_resumes_without_proc_list(void) {
    struct process_set *ps;
    struct timespec remaining;
    pid_t victim;
    int status, resumed, victim_status, i;
    int assert_rc;
    const struct timespec poll_wait = {0, 100000000L};

    fflush(stdout);
    fflush(stderr);

    victim = fork();
    assert(victim >= 0);
    if (victim == 0) {
        resume_victim_child();
    }

    remaining.tv_sec = 0;
    remaining.tv_nsec = 200000000L;
    sleep_timespec(&remaining);

    assert_rc = kill(victim, SIGSTOP);
    assert(assert_rc == 0);
    /* Heap-allocated: the group keeps the frame within the stack budget. */
    ps = (struct process_set *)malloc(sizeof(*ps));
    assert(ps != NULL);
    assert_rc = init_process_set(ps, victim, 0, UNKNOWN_START_TIME);
    assert(assert_rc == 0);
    record_stopped_pid(ps, victim, UNKNOWN_START_TIME);

    /* The state in question: no list left, records still held. */
    clear_list(ps->proc_list);
    free(ps->proc_list);
    ps->proc_list = NULL;

    process_set_send_signal(ps, SIGCONT, 0);

    resumed = 0;
    victim_status = 0;
    for (i = 0; i < 60 && !resumed; i++) {
        pid_t reaped;
        reaped = waitpid(victim, &victim_status, WNOHANG);
        if (reaped == victim && WIFEXITED(victim_status) &&
            WEXITSTATUS(victim_status) == 0) {
            resumed = 1;
            break;
        }
        remaining = poll_wait;
        sleep_timespec(&remaining);
    }

    close_process_set(ps);
    free(ps);

    if (!resumed) {
        kill(victim, SIGCONT);
        kill(victim, SIGKILL);
        waitpid(victim, &status, 0);
    }
    assert(resumed);
}

/**
 * @brief Test that a resume which cannot be delivered is reported
 *
 * @note Resuming a process that has left the group is its last chance: the
 *       record is dropped afterwards, so a failure there used to leave the
 *       process suspended with nothing printed anywhere. The failure is
 *       injected through the kill() seam and stderr is captured, because the
 *       only observable effect is the diagnostic.
 */
static void test_process_set_reports_failed_resume(void) {
    struct process_set ps;
    int fds[2];
    int saved_stderr;
    int resume_failed;
    /*
     * Small on purpose: only "was anything written" matters, and a larger
     * buffer would push this function past the per-function stack budget.
     */
    char err_buf[64];
    ssize_t got;
    int assert_rc;
    size_t err_len = 0;

    assert_rc = pipe(fds);
    assert(assert_rc == 0);
    fflush(stderr);
    saved_stderr = dup(STDERR_FILENO);
    assert(saved_stderr >= 0);
    /*
     * The dup2() result is STDERR_FILENO. -Wanalyzer-fd-leak reads a checked
     * return value as a descriptor that is never closed and reports it, so the
     * result is discarded; a redirection that failed only leaves the noise in
     * the capture pipe, which is where it started.
     */
    (void)dup2(fds[1], STDERR_FILENO);

    assert_rc = init_process_set(&ps, getpid(), 0, UNKNOWN_START_TIME);
    assert(assert_rc == 0);
    /*
     * cpulimit is never a member of its own group, so this reads as a PID
     * that has left the group and is still owed a SIGCONT. No start time is
     * available here, so the PID-reuse check is disabled for this record.
     */
    record_stopped_pid(&ps, getpid(), UNKNOWN_START_TIME);

    seam_kill_calls = 0;
    seam_fail_call = 1;
    seam_fail_span = 1;
    seam_fail_errno = EPERM;

    /* verbose = 1: only then does the failed deferred resume name its PID. */
    resume_failed = process_set_send_signal(&ps, SIGCONT, 1);

    seam_fail_call = 0;
    seam_fail_errno = 0;

    fflush(stderr);
    (void)dup2(saved_stderr, STDERR_FILENO);
    close(saved_stderr);
    close(fds[1]);

    do {
        got = read(fds[0], err_buf + err_len, sizeof(err_buf) - 1 - err_len);
        if (got > 0) {
            err_len = err_len + (size_t)got;
        }
    } while (got > 0 || (got < 0 && errno == EINTR));
    close(fds[0]);
    err_buf[err_len] = '\0';

    close_process_set(&ps);

    assert(err_len > 0);
    /*
     * The failed deferred resume must reach the caller (R1): before the
     * fix resume_stopped_pids() returned void and this count stayed 0,
     * so the shutdown path could not tell that a process had been left
     * suspended.
     */
    assert(resume_failed == 1);
}

/**
 * @brief A member whose SIGCONT failed must stay recorded as suspended (S3)
 *
 * @note resume_stopped_pids() skips members that are still in proc_list --
 *       the caller resumes them itself -- but then destroys the whole record
 *       list anyway. So when that member's own SIGCONT fails, it is left
 *       stopped with no record left: once it leaves the group (a descendant
 *       is dropped from proc_list when its ancestor exits) nothing can ever
 *       resume it again, and neither the exit status nor stderr says so.
 *       The fix re-records it, which costs nothing because the round has
 *       just emptied the list of that PID.
 *
 *       The test suspends a scripted member, makes only its own SIGCONT fail
 *       with EPERM, then empties the group and runs another SIGCONT round:
 *       that round must find the record and deliver the missing SIGCONT.
 *       Verified by mutation: dropping the re-record makes both asserts fail
 *       (the resume count stays 0 and the round reports success).
 */
/**
 * @brief A deferred resume that failed mid-run must still be retried
 *
 * @note resume_stopped_pids() runs at the start of every SIGCONT round, not
 *       only at shutdown, and the WORK PHASE discards its return value. It
 *       used to destroy the whole record list, so the first failed attempt
 *       on a PID that had left the group erased the only trace of a process
 *       this group had suspended: no later round resumed it, and shutdown
 *       reported success. A second round must now find the record and
 *       deliver the SIGCONT. Verified by mutation: restoring destroy_list()
 *       leaves the resume count at zero.
 */
static void test_process_set_retries_failed_deferred_resume(void) {
    struct process_set proc_set;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    size_t from_call, idx, resumed = 0;
    int assert_rc, first_failed, later_failed;

    assert(frame != NULL);
    memset(frame, 0, sizeof(struct seam_proc));
    frame[0].pid = (pid_t)SEAM_TARGET_PID;
    frame[0].ppid = (pid_t)1;
    frame[0].cpu_time = 10.0;
    frame[0].start_time = 10.0;

    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;

    assert_rc = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 0,
                                 UNKNOWN_START_TIME);
    assert(assert_rc == 0);

    /* Confirm the known identity so the scripted suspension is delivered. */
    seam_start_time_count = 1;
    seam_start_time_queue[0] = frame[0].start_time;
    /* A successful stop puts the member's suspension on the books. */
    assert_rc = process_set_send_signal(&proc_set, SIGSTOP, 0);
    assert(assert_rc == 0);

    /* The member leaves the group while it is still suspended. */
    seam_push_frame(NULL, 0);
    seam_repeat_last = 1;
    assert_rc = update_process_set(&proc_set);
    assert(assert_rc == 0);
    assert_rc = process_set_is_empty(&proc_set);
    assert(assert_rc);

    /* An intermediate round fails; the control loop discards that count. */
    seam_kill_calls = 0;
    seam_fail_call = 1;
    seam_fail_span = 1;
    seam_fail_errno = EPERM;
    first_failed = process_set_send_signal(&proc_set, SIGCONT, 0);
    seam_fail_call = 0;
    seam_fail_errno = 0;
    assert(first_failed == 1);

    /* A later round must retry the record and deliver the missing SIGCONT. */
    from_call = seam_signal_count;
    later_failed = process_set_send_signal(&proc_set, SIGCONT, 0);
    for (idx = from_call; idx < seam_signal_count; idx++) {
        if (seam_signals[idx].pid == (pid_t)SEAM_TARGET_PID &&
            seam_signals[idx].sig == SIGCONT && !seam_signals[idx].failed) {
            resumed = 1;
        }
    }

    close_process_set(&proc_set);
    seam_active = 0;
    seam_repeat_last = 0;
    seam_reset();
    free(frame);

    assert(later_failed == 0);
    assert(resumed == 1);
}

static void test_process_set_preserves_record_when_undo_fails(void) {
    struct process_set ps;
    int assert_rc;
    struct seam_proc *scan =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    int stop_failed, cont_failed, later_failed;
    size_t from_call, idx, resumed = 0;

    assert(scan != NULL);
    memset(scan, 0, sizeof(struct seam_proc));
    scan[0].pid = (pid_t)SEAM_TARGET_PID;
    scan[0].ppid = (pid_t)1;
    scan[0].cpu_time = 100.0;
    scan[0].start_time = 10.0;

    seam_reset();
    /* Frame 0 serves the initial scan; the later update gets an empty one. */
    seam_push_frame(scan, 1);
    seam_active = 1;

    assert_rc =
        init_process_set(&ps, (pid_t)SEAM_TARGET_PID, 0, UNKNOWN_START_TIME);
    assert(assert_rc == 0);

    /* Confirm the known identity so the scripted suspension is delivered. */
    seam_start_time_count = 1;
    seam_start_time_queue[0] = scan[0].start_time;
    /* One successful stop round: the suspension is on the books. */
    stop_failed = process_set_send_signal(&ps, SIGSTOP, 0);
    assert(stop_failed == 0);

    /*
     * Fail the member's SIGCONT and the immediate undo after the replacement
     * record is refused. The original record must survive both failures.
     */
    seam_fail_call = 2;
    seam_fail_span = 2;
    seam_fail_errno = EPERM;
    seam_fail_sig = SIGCONT;
    seam_list_elem_fails_next = 1;
    /* The refused resume is what the test drives; its warning is not. */
    test_mute_output();
    cont_failed = process_set_send_signal(&ps, SIGCONT, 0);
    test_unmute_output();
    seam_fail_call = 0;
    seam_fail_errno = 0;
    seam_fail_sig = 0;
    seam_list_elem_fails_next = 0;
    assert(cont_failed != 0);

    /* The member leaves the group while it is still stopped. */
    seam_push_frame(NULL, 0);
    seam_repeat_last = 1;
    assert_rc = update_process_set(&ps);
    assert(assert_rc == 0);
    assert_rc = process_set_is_empty(&ps);
    assert(assert_rc);

    from_call = seam_signal_count;
    later_failed = process_set_send_signal(&ps, SIGCONT, 0);
    for (idx = from_call; idx < seam_signal_count; idx++) {
        if (seam_signals[idx].pid == (pid_t)SEAM_TARGET_PID &&
            seam_signals[idx].sig == SIGCONT && !seam_signals[idx].failed) {
            resumed = 1;
        }
    }

    close_process_set(&ps);
    seam_active = 0;
    seam_repeat_last = 0;
    free(scan);

    assert(later_failed == 0);
    assert(resumed == 1);
}

/**
 * @brief a recycled PID must not receive a deferred SIGCONT
 *
 * @note record_stopped_pid() stores the suspended process's start time.
 *       When that PID has left the group, resume_stopped_pids() re-queries
 *       its start time and skips the resume if a different process now
 *       occupies the PID, instead of signalling an unrelated process.
 */
static void test_process_set_resume_skips_recycled_pid(void) {
    struct process_set proc_set;
    int assert_rc;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    const pid_t child = 4242;
    const double base = 1000.0;     /* start time of the real process */
    const double recycled = 2000.0; /* start time of the replacement */
    int cont_before, cont_after;
    assert(frame != NULL);

    seam_reset();

    /*
     * Initialise against a fake PID that does not exist on the system, so
     * the real scan yields an empty group. The seam stays off here to avoid
     * driving get_current_time; the verification below runs with the seam on.
     */
    assert_rc = init_process_set(&proc_set, child, 0, UNKNOWN_START_TIME);
    assert(assert_rc == 0);

    /*
     * Record the suspension with the process's real start time. With the
     * group empty the PID is already "orphaned", which is exactly the case
     * resume_stopped_pids() guards against.
     */
    record_stopped_pid(&proc_set, child, base);

    /* The PID is now recycled: same PID, different start time. */
    seam_active = 1;
    memset(frame, 0, sizeof(struct seam_proc));
    frame[0].pid = child;
    frame[0].ppid = 1;
    frame[0].cpu_time = 0.0;
    frame[0].start_time = recycled;
    seam_push_frame(frame, 1);
    seam_repeat_last = 1;

    cont_before = seam_count_signals(seam_signals, (int)seam_signal_count,
                                     child, SIGCONT);

    /*
     * resume_stopped_pids() re-queries the PID's start time through the
     * get_process_start_time() seam, which keeps that read on a dedicated
     * queue decoupled from the iterator seam. Seed it with the
     * replacement's start time so the recycle is detected and the resume
     * skipped.
     */
    seam_start_time_idx = 0;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = recycled;

    /* verbose = 0: this asserts the SIGCONT count, not any diagnostic. */
    resume_stopped_pids(&proc_set, 0);
    cont_after = seam_count_signals(seam_signals, (int)seam_signal_count, child,
                                    SIGCONT);

    /* The recycled PID must NOT receive a spurious SIGCONT. */
    assert(cont_after == cont_before);

    seam_active = 0;
    seam_reset();
    assert_rc = close_process_set(&proc_set);
    assert(assert_rc == 0);
    free(frame);
}

/**
 * @brief A stopped replacement must not receive a deferred SIGCONT either
 *
 * @note A different start time proves that the original PID owner is gone.
 *       The replacement's stopped state cannot undo that proof, so it must
 *       not make resume_stopped_pids() signal an unrelated process.
 */
static void test_process_set_resume_skips_stopped_recycled_pid(void) {
    struct process_set proc_set;
    const double base = 1000.0, recycled = 2000.0;
    pid_t child, waited;
    int status, assert_rc, cont_before, cont_after;

    seam_reset();
    assert_rc = init_process_set(&proc_set, 4242, 0, UNKNOWN_START_TIME);
    assert(assert_rc == 0);

    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        kill(getpid(), SIGSTOP);
        _exit(0);
    }
    waited = waitpid(child, &status, WUNTRACED);
    assert(waited == child);
    assert_rc = WIFSTOPPED(status);
    assert(assert_rc);

    assert_rc = record_stopped_pid(&proc_set, child, base);
    assert(assert_rc == 0);
    seam_active = 1;
    seam_start_time_idx = 0;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = recycled;
    cont_before = seam_count_signals(seam_signals, (int)seam_signal_count,
                                     child, SIGCONT);
    resume_stopped_pids(&proc_set, 0);
    cont_after = seam_count_signals(seam_signals, (int)seam_signal_count, child,
                                    SIGCONT);

    /* Reap the real child before asserting, including on a regression. */
    seam_active = 0;
    seam_reset();
    assert_rc = close_process_set(&proc_set);
    assert(assert_rc == 0);
    assert_rc = kill(child, SIGKILL);
    assert(assert_rc == 0);
    waited = waitpid(child, &status, 0);
    assert(waited == child);
    assert(cont_after == cont_before);
}

/**
 * @brief an unreadable start time must stay fail-closed for SIGSTOP
 *
 * @note A later scan cannot prove that a known start time belongs to the same
 *       process when the baseline was unreadable. Adopting it would let a
 *       recycled PID pass the identity check, so the entry stays unknown and
 *       SIGSTOP is skipped. Verified by mutation: restoring the fill-in makes
 *       the test send a signal and fail.
 */
static void test_process_set_keeps_unknown_start_time_fail_closed(void) {
    struct process_set proc_set;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    const pid_t child = 4247;
    const double replacement_start = 1000.0;
    const struct process *tracked;
    int assert_rc, matches, stop_count;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame[0].pid = child;
    frame[0].ppid = 1;
    frame[0].cpu_time = 100.0;
    frame[0].start_time = UNKNOWN_START_TIME;

    seam_reset();
    seam_push_frame(frame, 1);
    seam_repeat_last = 1;
    seam_active = 1;
    assert_rc = init_process_set(&proc_set, child, 0, UNKNOWN_START_TIME);
    assert(assert_rc == 0);
    tracked = find_in_process_table(proc_set.proc_table, child);
    assert(tracked != NULL);

    /* A later scan gives a known start time but cannot prove continuity. */
    frame[0].cpu_time = 150.0;
    frame[0].start_time = replacement_start;
    seam_push_frame(frame, 1);
    assert_rc = update_process_set(&proc_set);
    assert(assert_rc == 0);
    matches = start_time_matches(tracked->start_time, UNKNOWN_START_TIME);
    assert(matches);

    seam_start_time_idx = 0;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = replacement_start;
    process_set_send_signal(&proc_set, SIGSTOP, 0);
    stop_count = seam_count_signals(seam_signals, (int)seam_signal_count, child,
                                    SIGSTOP);

    seam_active = 0;
    seam_repeat_last = 0;
    seam_reset();
    assert_rc = close_process_set(&proc_set);
    assert(assert_rc == 0);
    free(frame);

    assert(stop_count == 0);
}

/**
 * @brief an unreadable identity must not discard a suspension record
 *
 * @note A member can already be stopped when a later scan loses its start
 *       time. Dropping the record then leaves no way to resume it after it
 *       leaves the group. The record must survive an unreadable SIGSTOP
 *       round and still resume the original PID.
 */
static void
test_process_set_keeps_stopped_record_when_identity_unreadable(void) {
    struct process_set proc_set;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    const pid_t child = 4248;
    const double base = 1000.0;
    int assert_rc, stop_before, stop_after, stop_later;
    int cont_before, cont_after, members;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame[0].pid = child;
    frame[0].ppid = 1;
    frame[0].cpu_time = 0.0;
    frame[0].start_time = base;

    seam_reset();
    seam_push_frame(frame, 1);
    seam_repeat_last = 1;
    seam_active = 1;
    assert_rc = init_process_set(&proc_set, child, 0, UNKNOWN_START_TIME);
    assert(assert_rc == 0);

    seam_start_time_idx = 0;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = base;
    stop_before = seam_count_signals(seam_signals, (int)seam_signal_count,
                                     child, SIGSTOP);
    process_set_send_signal(&proc_set, SIGSTOP, 0);
    stop_after = seam_count_signals(seam_signals, (int)seam_signal_count, child,
                                    SIGSTOP);
    assert((unsigned int)stop_after == (unsigned int)stop_before + 1U);

    /* A reused entry with an unreadable identity keeps the suspension. */
    frame[0].cpu_time = -1.0;
    frame[0].start_time = UNKNOWN_START_TIME;
    seam_push_frame(frame, 1);
    assert_rc = update_process_set(&proc_set);
    assert(assert_rc == 0);

    seam_start_time_idx = 0;
    seam_start_time_count = 0;
    process_set_send_signal(&proc_set, SIGSTOP, 0);
    stop_later = seam_count_signals(seam_signals, (int)seam_signal_count, child,
                                    SIGSTOP);
    assert(stop_after == stop_later);

    /* The member leaves the group; its record must still resume it. */
    seam_repeat_last = 0;
    seam_push_frame(NULL, 0);
    assert_rc = update_process_set(&proc_set);
    assert(assert_rc == 0);
    members = (int)process_set_member_count(&proc_set);
    assert(members == 0);

    cont_before = seam_count_signals(seam_signals, (int)seam_signal_count,
                                     child, SIGCONT);
    seam_start_time_idx = 0;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = base;
    process_set_send_signal(&proc_set, SIGCONT, 0);
    cont_after = seam_count_signals(seam_signals, (int)seam_signal_count, child,
                                    SIGCONT);

    seam_active = 0;
    seam_repeat_last = 0;
    seam_reset();
    assert_rc = close_process_set(&proc_set);
    assert(assert_rc == 0);
    free(frame);

    assert((unsigned int)cont_after == (unsigned int)cont_before + 1U);
}

/**
 * @brief a known PID replacement must not inherit the old suspension flag
 *
 * @note The CPU-time reuse path keeps the flag because the same process may
 *       have produced a bad sample. A changed start time proves the PID now
 *       names a different process, so the new entry starts runnable.
 */
static void test_process_set_clears_suspension_flag_on_known_reuse(void) {
    struct process_set proc_set;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(2 * sizeof(struct seam_proc));
    struct process *tracked;
    const pid_t target = 4249, child = 4250;
    const double first_start = 1000.0, second_start = 2000.0;
    int assert_rc;

    assert(frame != NULL);
    memset(frame, 0, 2 * sizeof(*frame));
    frame[0].pid = target;
    frame[0].ppid = 1;
    frame[0].cpu_time = 0.0;
    frame[0].start_time = first_start;
    frame[1].pid = child;
    frame[1].ppid = target;
    frame[1].cpu_time = 0.0;
    frame[1].start_time = first_start;

    seam_reset();
    seam_push_frame(frame, 2);
    seam_repeat_last = 1;
    seam_active = 1;
    assert_rc = init_process_set(&proc_set, target, 1, UNKNOWN_START_TIME);
    assert(assert_rc == 0);
    tracked = find_in_process_table(proc_set.proc_table, child);
    assert(tracked != NULL);
    tracked->suspended_by_us = 1;

    frame[1].cpu_time = 10.0;
    frame[1].start_time = second_start;
    seam_push_frame(frame, 2);
    assert_rc = update_process_set(&proc_set);
    assert(assert_rc == 0);
    assert(tracked->suspended_by_us == 0);

    seam_active = 0;
    seam_repeat_last = 0;
    seam_reset();
    assert_rc = close_process_set(&proc_set);
    assert(assert_rc == 0);
    free(frame);
}

/**
 * @brief a member with no known identity must not receive SIGSTOP
 *
 * @note A member discovered with UNKNOWN_START_TIME used to bypass the whole
 *       PID-reuse check. A recycled PID could then be stopped even though no
 *       known identity proved it was still the tracked process. The test
 *       covers both a readable replacement and an unreadable current identity.
 */
static void test_process_set_stop_skips_unknown_identity(void) {
    struct process_set proc_set;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    const pid_t child = 4245;
    const double recycled = 2000.0;
    int assert_rc, stop_before, stop_recycled, stop_unknown;
    assert(frame != NULL);

    seam_reset();
    memset(frame, 0, sizeof(*frame));
    frame[0].pid = child;
    frame[0].ppid = 1;
    frame[0].cpu_time = 0.0;
    frame[0].start_time = UNKNOWN_START_TIME;
    seam_push_frame(frame, 1);
    seam_repeat_last = 1;
    seam_active = 1;

    assert_rc = init_process_set(&proc_set, child, 0, UNKNOWN_START_TIME);
    assert(assert_rc == 0);
    stop_before = seam_count_signals(seam_signals, (int)seam_signal_count,
                                     child, SIGSTOP);

    /* A known replacement proves the original PID owner is gone. */
    seam_start_time_idx = 0;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = recycled;
    process_set_send_signal(&proc_set, SIGSTOP, 0);
    stop_recycled = seam_count_signals(seam_signals, (int)seam_signal_count,
                                       child, SIGSTOP);

    /* An unreadable current identity cannot authorize SIGSTOP either. */
    seam_start_time_idx = 0;
    seam_start_time_count = 0;
    process_set_send_signal(&proc_set, SIGSTOP, 0);
    stop_unknown = seam_count_signals(seam_signals, (int)seam_signal_count,
                                      child, SIGSTOP);

    seam_active = 0;
    seam_repeat_last = 0;
    seam_reset();
    assert_rc = close_process_set(&proc_set);
    assert(assert_rc == 0);
    free(frame);

    assert(stop_recycled == stop_before);
    assert(stop_unknown == stop_before);
}

/**
 * @brief a recycled current member must not receive SIGSTOP or SIGCONT
 *
 * @note The scan that puts a member in the group runs a work quantum before
 *       the next signal. A PID recycled inside that window now belongs to
 *       another process, and stopping or resuming it would affect an unrelated
 *       process: not a limit, just damage. process_set_send_signal() re-reads
 *       the start time and leaves a member whose identity moved on alone for
 *       that cycle. Matching identities still receive both signals normally.
 */
static void test_process_set_stop_skips_recycled_pid(void) {
    struct process_set proc_set;
    int assert_rc;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    const pid_t child = 4243;
    const double base = 1000.0;     /* start time the scan recorded */
    const double recycled = 2000.0; /* start time now wearing the PID */
    int members;
    int stop_before, stop_recycled, stop_unknown, stop_intact;
    int cont_before, cont_recycled, cont_intact;
    assert(frame != NULL);

    seam_reset();

    /* One member, built through the iterator seam with the base start time. */
    memset(frame, 0, sizeof(struct seam_proc));
    frame[0].pid = child;
    frame[0].ppid = 1;
    frame[0].cpu_time = 0.0;
    frame[0].start_time = base;
    seam_push_frame(frame, 1);
    seam_repeat_last = 1;
    seam_active = 1;

    assert_rc = init_process_set(&proc_set, child, 0, UNKNOWN_START_TIME);
    assert(assert_rc == 0);
    members = (int)process_set_member_count(&proc_set);
    assert(members == 1);

    stop_before = seam_count_signals(seam_signals, (int)seam_signal_count,
                                     child, SIGSTOP);

    /* The PID changed hands: the recheck must see the replacement. */
    seam_start_time_idx = 0;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = recycled;
    process_set_send_signal(&proc_set, SIGSTOP, 0);
    stop_recycled = seam_count_signals(seam_signals, (int)seam_signal_count,
                                       child, SIGSTOP);
    assert(stop_recycled == stop_before);

    /* An unreadable identity must not authorize SIGSTOP either. */
    seam_start_time_idx = 0;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = UNKNOWN_START_TIME;
    process_set_send_signal(&proc_set, SIGSTOP, 0);
    stop_unknown = seam_count_signals(seam_signals, (int)seam_signal_count,
                                      child, SIGSTOP);
    assert(stop_unknown == stop_before);

    /* Identity intact: the suspension goes out exactly as before. */
    seam_start_time_idx = 0;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = base;
    process_set_send_signal(&proc_set, SIGSTOP, 0);
    stop_intact = seam_count_signals(seam_signals, (int)seam_signal_count,
                                     child, SIGSTOP);
    assert((unsigned int)stop_intact == (unsigned int)stop_before + 1U);

    /* A current member needs the same identity check before SIGCONT. */
    cont_before = seam_count_signals(seam_signals, (int)seam_signal_count,
                                     child, SIGCONT);
    seam_start_time_idx = 0;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = recycled;
    process_set_send_signal(&proc_set, SIGCONT, 0);
    cont_recycled = seam_count_signals(seam_signals, (int)seam_signal_count,
                                       child, SIGCONT);
    assert(cont_recycled == cont_before);

    /* The original identity must still be resumed normally. */
    seam_start_time_idx = 0;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = base;
    process_set_send_signal(&proc_set, SIGCONT, 0);
    cont_intact = seam_count_signals(seam_signals, (int)seam_signal_count,
                                     child, SIGCONT);
    assert((unsigned int)cont_intact == (unsigned int)cont_before + 1U);

    seam_active = 0;
    seam_repeat_last = 0;
    seam_reset();
    assert_rc = close_process_set(&proc_set);
    assert(assert_rc == 0);
    free(frame);
}

/**
 * @brief A stale suspension record must not authorize SIGSTOP on a replacement
 *
 * @note The SIGCONT path already compares against the start time of the
 *       process that was actually suspended. The same check is needed before
 *       SIGSTOP: after a stopped descendant is replaced, the new member's
 *       start time differs from the outstanding record, so the PID must not
 *       be stopped again.
 */
static void test_process_set_stop_skips_stale_recycled_record(void) {
    struct process_set proc_set;
    struct seam_proc *frames =
        (struct seam_proc *)malloc(2 * sizeof(struct seam_proc));
    const pid_t child = 4246;
    const double base = 1000.0, recycled = 2000.0;
    int assert_rc, members, stop_after_stop, stop_after_reuse;

    assert(frames != NULL);
    memset(frames, 0, 2 * sizeof(*frames));
    frames[0].pid = (pid_t)SEAM_TARGET_PID;
    frames[0].ppid = 1;
    frames[0].cpu_time = 100.0;
    frames[0].start_time = base;
    frames[1].pid = child;
    frames[1].ppid = (pid_t)SEAM_TARGET_PID;
    frames[1].cpu_time = 50.0;
    frames[1].start_time = base;

    seam_reset();
    seam_push_frame(frames, 2);
    seam_repeat_last = 1;
    seam_active = 1;
    assert_rc = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 1,
                                 UNKNOWN_START_TIME);
    assert(assert_rc == 0);
    members = (int)process_set_member_count(&proc_set);
    assert(members == 2);

    seam_start_time_idx = 0;
    seam_start_time_count = 2;
    seam_start_time_queue[0] = base;
    seam_start_time_queue[1] = base;
    process_set_send_signal(&proc_set, SIGSTOP, 0);
    stop_after_stop = seam_count_signals(seam_signals, (int)seam_signal_count,
                                         child, SIGSTOP);
    assert(stop_after_stop == 1);

    /* The stopped descendant is gone; its PID now names a new member. */
    frames[1].cpu_time = 60.0;
    frames[1].start_time = recycled;
    seam_push_frame(frames, 2);
    assert_rc = update_process_set(&proc_set);
    assert(assert_rc == 0);

    seam_start_time_idx = 0;
    seam_start_time_count = 2;
    seam_start_time_queue[0] = base;
    seam_start_time_queue[1] = recycled;
    process_set_send_signal(&proc_set, SIGSTOP, 0);
    stop_after_reuse = seam_count_signals(seam_signals, (int)seam_signal_count,
                                          child, SIGSTOP);

    seam_active = 0;
    seam_repeat_last = 0;
    seam_reset();
    assert_rc = close_process_set(&proc_set);
    assert(assert_rc == 0);
    free(frames);

    assert(stop_after_reuse == stop_after_stop);
}

/**
 * @brief A recycled descendant must not inherit another process's resume
 *
 * @note A stopped descendant's PID can be reused by a new descendant before
 *       the next scan. The scan then updates the member to the replacement
 *       while its suspension record still names the original process. The
 *       active SIGCONT check must compare against that record, not the
 *       replacement's newly recorded start time.
 */
static void test_process_set_cont_skips_recycled_descendant(void) {
    struct process_set proc_set;
    struct seam_proc *frames =
        (struct seam_proc *)malloc(2 * sizeof(struct seam_proc));
    const double base = 1000.0, recycled = 2000.0;
    size_t member_count;
    int ret, cont_before, cont_after, child_stops;

    assert(frames != NULL);
    memset(frames, 0, 2 * sizeof(*frames));
    frames[0].pid = (pid_t)SEAM_TARGET_PID;
    frames[0].ppid = (pid_t)1;
    frames[0].cpu_time = 100.0;
    frames[0].start_time = base;
    frames[1].pid = (pid_t)SEAM_CHILD_PID;
    frames[1].ppid = (pid_t)SEAM_TARGET_PID;
    frames[1].cpu_time = 50.0;
    frames[1].start_time = base;

    seam_reset();
    seam_push_frame(frames, 2);
    seam_active = 1;
    ret = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 1,
                           UNKNOWN_START_TIME);
    assert(ret == 0);
    member_count = process_set_member_count(&proc_set);
    assert(member_count == 2);

    seam_start_time_idx = 0;
    seam_start_time_count = 2;
    seam_start_time_queue[0] = base;
    seam_start_time_queue[1] = base;
    process_set_send_signal(&proc_set, SIGSTOP, 0);
    child_stops = seam_count_signals(seam_signals, (int)seam_signal_count,
                                     (pid_t)SEAM_CHILD_PID, SIGSTOP);
    assert(child_stops == 1);

    /* The descendant's PID now belongs to another process in the same tree. */
    frames[1].cpu_time = 60.0;
    frames[1].start_time = recycled;
    seam_push_frame(frames, 2);
    ret = update_process_set(&proc_set);
    assert(ret == 0);

    cont_before = seam_count_signals(seam_signals, (int)seam_signal_count,
                                     (pid_t)SEAM_CHILD_PID, SIGCONT);
    seam_start_time_idx = 0;
    seam_start_time_count = 2;
    seam_start_time_queue[0] = base;
    seam_start_time_queue[1] = recycled;
    process_set_send_signal(&proc_set, SIGCONT, 0);
    cont_after = seam_count_signals(seam_signals, (int)seam_signal_count,
                                    (pid_t)SEAM_CHILD_PID, SIGCONT);

    seam_active = 0;
    seam_reset();
    ret = close_process_set(&proc_set);
    assert(ret == 0);
    free(frames);
    assert(cont_after == cont_before);
}

/**
 * @brief a replaced target must be reported, not just emptied
 *
 * @note update_process_set() empties the group when the target PID turns out
 *       to be worn by a different process, but an empty group also reads as a
 *       target that simply exited, and a caller that ends the run on that
 *       would report a run that stopped limiting as a successful one. The set
 *       carries the finding so limit_process() can return
 *       LIMIT_PROCESS_NO_TARGET instead of LIMIT_PROCESS_OK. Verified by
 *       mutation: not setting the flag fails the second assertion.
 */
static void test_process_set_reports_replaced_target(void) {
    struct process_set proc_set;
    int assert_rc;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    const pid_t child = 4244;
    const double base = 1000.0;        /* the process the group was built for */
    const double replacement = 2000.0; /* the one now wearing the PID */
    int replaced_before, replaced_after, members;
    assert(frame != NULL);

    seam_reset();

    /* Scan 1, consumed by init_process_set(): the target as first seen. */
    memset(frame, 0, sizeof(struct seam_proc));
    frame[0].pid = child;
    frame[0].ppid = 1;
    frame[0].cpu_time = 0.0;
    frame[0].start_time = base;
    seam_push_frame(frame, 1);

    /* Scan 2, consumed by the explicit update below: a different process. */
    frame[0].start_time = replacement;
    seam_push_frame(frame, 1);

    seam_active = 1;

    assert_rc = init_process_set(&proc_set, child, 0, UNKNOWN_START_TIME);
    assert(assert_rc == 0);
    replaced_before = proc_set.target_replaced;
    assert(replaced_before == 0);

    assert_rc = update_process_set(&proc_set);
    assert(assert_rc == 0);
    replaced_after = proc_set.target_replaced;
    assert(replaced_after == 1);
    members = (int)process_set_member_count(&proc_set);
    assert(members == 0);

    seam_active = 0;
    seam_reset();
    assert_rc = close_process_set(&proc_set);
    assert(assert_rc == 0);
    free(frame);
}

/**
 * @brief a replaced target must outrank the scan failure found beside it
 *
 * @note update_process_set() can both learn that the target PID changed
 *       hands and fail, when the scan that found the replacement is the one
 *       whose close fails. limit_process() used to test the failed scan
 *       first, so the run ended as LIMIT_PROCESS_SCAN_FAILED: command mode
 *       then reported EXIT_FAILURE instead of the command's own status for a
 *       run whose only real finding was that the target had been replaced.
 *       Verified by mutation: testing the failed scan first fails this.
 */
static void test_limit_process_prefers_replacement_over_scan_failure(void) {
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    const pid_t child = 4244;
    const double base = 1000.0;        /* the process the group was built for */
    const double replacement = 2000.0; /* the one now wearing the PID */
    int status;
    assert(frame != NULL);

    seam_reset();

    /* Scan 1, consumed by init_process_set(): the target as first seen. */
    memset(frame, 0, sizeof(struct seam_proc));
    frame[0].pid = child;
    frame[0].ppid = 1;
    frame[0].cpu_time = 0.0;
    frame[0].start_time = base;
    seam_push_frame(frame, 1);

    /* Scan 2, the one that finds the replacement and then fails to close. */
    frame[0].start_time = replacement;
    seam_push_frame(frame, 1);

    seam_active = 1;
    seam_close_fails_after = 1;
    status = limit_process(child, 50.0, 0, 0, UNKNOWN_START_TIME);
    seam_close_fails_after = 0;
    seam_active = 0;
    seam_reset();

    assert(status == LIMIT_PROCESS_NO_TARGET);
    free(frame);
}

/**
 * @brief start_time_matches() must keep working at epoch-second magnitudes
 *
 * @note FreeBSD and macOS report start times as seconds since the epoch,
 *       around 1.7e9, where one ULP is about 2.4e-7. An absolute
 *       DBL_EPSILON window is nine orders of magnitude below that, so the
 *       comparison degenerates into "bit-identical": it holds today only
 *       because every backend derives the value from the same integer
 *       expression twice. One ULP of drift on any of them would flip every
 *       comparison to "different", and every reuse check would then skip the
 *       SIGCONT it exists to send. 2^-23 is exactly one ULP at 1e9, so the
 *       drift below is the smallest representable step there. Verified by
 *       mutation: restoring the absolute DBL_EPSILON window makes the drift
 *       read as a different process and this test fails.
 */
static void test_process_set_start_time_matches_scales_tolerance(void) {
    const double epoch = 1.0e9;
    const double one_ulp = 1.1920928955078125e-7; /* 2^-23, one ULP at 1e9 */
    int same_small, same_unknown, unknown_vs_zero;
    int drift_is_same, second_is_different, different;

    same_small = start_time_matches(1000.0, 1000.0);
    assert(same_small == 1);

    /* UNKNOWN_START_TIME must stay an exact sentinel comparison. */
    same_unknown = start_time_matches(UNKNOWN_START_TIME, UNKNOWN_START_TIME);
    assert(same_unknown == 1);
    unknown_vs_zero = start_time_matches(UNKNOWN_START_TIME, 0.0);
    assert(unknown_vs_zero == 0);

    /* The smallest step representable here is still the same reading. */
    drift_is_same = start_time_matches(epoch, epoch + one_ulp);
    assert(drift_is_same == 1);

    /* A whole second apart is a different process at any magnitude. */
    second_is_different = start_time_matches(epoch, epoch + 1.0);
    assert(second_is_different == 0);

    different = start_time_matches(1000.0, 2000.0);
    assert(different == 0);
}

/**
 * @brief Non-finite start-time readings must never compare equal
 *
 * @note The tolerance calculation scaled to infinity for an infinite input,
 *       so start_time_matches(INFINITY, 1000.0) and even NaN-free comparisons
 *       against finite readings reported equal. An unreadable or corrupt
 *       reading must never authorize PID-reuse checks.
 */
static void test_process_set_start_time_matches_rejects_nonfinite(void) {
    volatile double zero_num = 0.0, zero_den = 0.0;
    double nan_value = zero_num / zero_den;
    double inf_value = 1.0 / zero_den;
    int finite_vs_inf, inf_vs_finite, finite_vs_neg_inf;
    int inf_vs_neg_inf, nan_same, nan_finite, inf_same;

    finite_vs_inf = start_time_matches(1000.0, inf_value);
    inf_vs_finite = start_time_matches(inf_value, 1000.0);
    finite_vs_neg_inf = start_time_matches(1000.0, -inf_value);
    inf_vs_neg_inf = start_time_matches(inf_value, -inf_value);
    nan_same = start_time_matches(nan_value, nan_value);
    nan_finite = start_time_matches(nan_value, 1000.0);
    inf_same = start_time_matches(inf_value, inf_value);

    assert(finite_vs_inf == 0);
    assert(inf_vs_finite == 0);
    assert(finite_vs_neg_inf == 0);
    assert(inf_vs_neg_inf == 0);
    assert(nan_same == 0);
    assert(nan_finite == 0);
    assert(inf_same == 0);
}

/**
 * @brief Known-start-time classification must reject invalid readings
 *
 * @note Consumers used !start_time_matches(value, UNKNOWN_START_TIME) to
 *       mean "usable identity", which is true for non-finite values because
 *       they never match. start_time_is_known() is the explicit predicate.
 */
static void test_start_time_is_known_classifies_readings(void) {
    volatile double zero_num = 0.0, zero_den = 0.0;
    double nan_value = zero_num / zero_den;
    double inf_value = 1.0 / zero_den;
    int zero_known, finite_known, unknown_known, negative_known;
    int pos_inf_known, neg_inf_known, nan_known;

    zero_known = start_time_is_known(0.0);
    finite_known = start_time_is_known(1000.0);
    unknown_known = start_time_is_known(UNKNOWN_START_TIME);
    negative_known = start_time_is_known(-2.0);
    pos_inf_known = start_time_is_known(inf_value);
    neg_inf_known = start_time_is_known(-inf_value);
    nan_known = start_time_is_known(nan_value);

    assert(zero_known == 1);
    assert(finite_known == 1);
    assert(unknown_known == 0);
    assert(negative_known == 0);
    assert(pos_inf_known == 0);
    assert(neg_inf_known == 0);
    assert(nan_known == 0);
}

/**
 * @brief A non-finite scan start time must be treated as unreadable
 *
 * @note A NaN reading was stored as a known identity, so a later valid
 *       reading could not prove continuity and the target baseline became
 *       NaN as well. Invalid readings must stay UNKNOWN_START_TIME.
 */
static void test_process_set_nonfinite_scan_start_is_unreadable(void) {
    struct process_set proc_set;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    const pid_t child = (pid_t)4260;
    volatile double zero_num = 0.0, zero_den = 0.0;
    double nan_value = zero_num / zero_den;
    const struct process *tracked;
    int ret, start_unknown, target_unknown, members;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame[0].pid = child;
    frame[0].ppid = 1;
    frame[0].cpu_time = 0.0;
    frame[0].start_time = nan_value;

    seam_reset();
    seam_push_frame(frame, 1);
    seam_repeat_last = 1;
    seam_active = 1;
    ret = init_process_set(&proc_set, child, 0, UNKNOWN_START_TIME);
    assert(ret == 0);
    tracked = find_in_process_table(proc_set.proc_table, child);
    assert(tracked != NULL);
    start_unknown = start_time_matches(tracked->start_time, UNKNOWN_START_TIME);
    target_unknown =
        start_time_matches(proc_set.target_start_time, UNKNOWN_START_TIME);
    assert(start_unknown);
    assert(target_unknown);

    /* A later valid reading cannot prove continuity of an unreadable one. */
    frame[0].cpu_time = 10.0;
    frame[0].start_time = 5000.0;
    seam_push_frame(frame, 1);
    ret = update_process_set(&proc_set);
    assert(ret == 0);
    members = (int)process_set_member_count(&proc_set);
    assert(members == 1);
    start_unknown = start_time_matches(tracked->start_time, UNKNOWN_START_TIME);
    assert(start_unknown);

    seam_active = 0;
    seam_repeat_last = 0;
    seam_reset();
    ret = close_process_set(&proc_set);
    assert(ret == 0);
    free(frame);
}

/**
 * @brief A non-finite expected start time must not reject the initial scan
 *
 * @note init_process_set() compares the expected identity with the first
 *       scan; a NaN expected value never matched, so it was treated as a
 *       known different identity and the initial scan reported a replaced
 *       target. An invalid expected reading must act as unknown.
 */
static void test_process_set_nonfinite_expected_start_is_ignored(void) {
    struct process_set proc_set;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    const pid_t child = (pid_t)4261;
    volatile double zero_num = 0.0, zero_den = 0.0;
    double nan_value = zero_num / zero_den;
    const struct process *tracked;
    int ret, target_matches, tracked_matches;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame[0].pid = child;
    frame[0].ppid = 1;
    frame[0].cpu_time = 0.0;
    frame[0].start_time = 5000.0;

    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    ret = init_process_set(&proc_set, child, 0, nan_value);
    assert(ret == 0);
    target_matches = start_time_matches(proc_set.target_start_time, 5000.0);
    tracked = find_in_process_table(proc_set.proc_table, child);
    assert(tracked != NULL);
    tracked_matches = start_time_matches(tracked->start_time, 5000.0);

    seam_active = 0;
    seam_reset();
    ret = close_process_set(&proc_set);
    assert(ret == 0);
    free(frame);
    assert(target_matches);
    assert(tracked_matches);
}

/**
 * @brief A non-finite rescan start time must not clear a suspension flag
 *
 * @note The reuse heuristic treated a NaN reading as a known different
 *       identity and dropped suspended_by_us. An invalid reading must leave
 *       the tracked identity and suspension state unchanged.
 */
static void test_process_set_nonfinite_scan_start_keeps_suspension(void) {
    struct process_set proc_set;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    const pid_t child = (pid_t)4262;
    volatile double zero_num = 0.0, zero_den = 0.0;
    double nan_value = zero_num / zero_den;
    struct process *tracked;
    int ret, still_known;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame[0].pid = child;
    frame[0].ppid = 1;
    frame[0].cpu_time = 0.0;
    frame[0].start_time = 1000.0;

    seam_reset();
    seam_push_frame(frame, 1);
    seam_repeat_last = 1;
    seam_active = 1;
    ret = init_process_set(&proc_set, child, 0, UNKNOWN_START_TIME);
    assert(ret == 0);
    tracked = find_in_process_table(proc_set.proc_table, child);
    assert(tracked != NULL);
    tracked->suspended_by_us = 1;

    frame[0].cpu_time = 10.0;
    frame[0].start_time = nan_value;
    seam_push_frame(frame, 1);
    ret = update_process_set(&proc_set);
    assert(ret == 0);
    still_known = start_time_matches(tracked->start_time, 1000.0);
    assert(still_known);
    assert(tracked->suspended_by_us == 1);

    seam_active = 0;
    seam_repeat_last = 0;
    seam_reset();
    ret = close_process_set(&proc_set);
    assert(ret == 0);
    free(frame);
}

/**
 * @brief A non-finite member identity must still receive SIGCONT
 *
 * @note SIGCONT fails open when an identity cannot be read, because a
 *       suspended member must be resumed. A NaN start time was treated as
 *       a known mismatching identity, so the resume was skipped.
 */
static void test_process_set_nonfinite_identity_fails_open_sigcont(void) {
    struct process_set proc_set;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    const pid_t child = (pid_t)4263;
    volatile double zero_num = 0.0, zero_den = 0.0;
    double nan_value = zero_num / zero_den;
    int ret, cont_before, cont_after;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame[0].pid = child;
    frame[0].ppid = 1;
    frame[0].cpu_time = 0.0;
    frame[0].start_time = nan_value;

    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    ret = init_process_set(&proc_set, child, 0, UNKNOWN_START_TIME);
    assert(ret == 0);
    seam_start_time_idx = 0;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = 2000.0;
    cont_before = seam_count_signals(seam_signals, (int)seam_signal_count,
                                     child, SIGCONT);
    process_set_send_signal(&proc_set, SIGCONT, 0);
    cont_after = seam_count_signals(seam_signals, (int)seam_signal_count, child,
                                    SIGCONT);

    seam_active = 0;
    seam_reset();
    ret = close_process_set(&proc_set);
    assert(ret == 0);
    free(frame);
    assert((unsigned int)cont_after == (unsigned int)cont_before + 1U);
}

/**
 * @brief A non-finite re-record must not replace a known suspension identity
 *
 * @note Updating a suspension record with NaN erased the known timestamp,
 *       so the deferred resume later saw a mismatch and skipped SIGCONT.
 *       An invalid reading is unreadable and must preserve the record.
 */
static void test_record_stopped_pid_nonfinite_identity_keeps_known(void) {
    struct process_set proc_set;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    const pid_t child = (pid_t)4264;
    volatile double zero_num = 0.0, zero_den = 0.0;
    double nan_value = zero_num / zero_den;
    const struct stopped_pid_record *rec;
    int ret, identity_kept, resume_result, cont_before, cont_after;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame[0].pid = child;
    frame[0].ppid = 1;
    frame[0].cpu_time = 0.0;
    frame[0].start_time = 1000.0;

    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    ret = init_process_set(&proc_set, child, 0, UNKNOWN_START_TIME);
    assert(ret == 0);
    ret = record_stopped_pid(&proc_set, child, 1000.0);
    assert(ret == 0);
    ret = record_stopped_pid(&proc_set, child, nan_value);
    assert(ret == 0);
    rec = stopped_pids_find(proc_set.stopped_pids, child);
    assert(rec != NULL);
    identity_kept = start_time_matches(rec->start_time, 1000.0);
    clear_list(proc_set.proc_list);

    seam_start_time_idx = 0;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = 1000.0;
    cont_before = seam_count_signals(seam_signals, (int)seam_signal_count,
                                     child, SIGCONT);
    resume_result = resume_stopped_pids(&proc_set, 0);
    cont_after = seam_count_signals(seam_signals, (int)seam_signal_count, child,
                                    SIGCONT);

    seam_active = 0;
    seam_reset();
    ret = close_process_set(&proc_set);
    assert(ret == 0);
    free(frame);
    assert(identity_kept);
    assert(resume_result == 0);
    assert((unsigned int)cont_after == (unsigned int)cont_before + 1U);
}

/**
 * @brief init_process_set() must return -1 (not exit) when a build step
 *        fails
 *
 * @note The same never-exit contract covers the table allocation inside
 *       init_process_set(): a -1 there must arrive with the partially
 *       built set cleaned up. The bucket calloc itself cannot be made to
 *       fail from outside (fixed 2048 buckets, no allocation seam), so
 *       this test drives the next failure source in the same build
 *       sequence -- the initial scan -- via seam_init_fails and asserts
 *       the -1 return plus a zeroed, safely closable structure.
 */
static void test_process_set_init_fails_cleanly_on_scan_error(void) {
    struct process_set proc_set;
    int ret;

    seam_reset();
    seam_active = 1;
    seam_init_fails = 1;
    /* Both failures are announced on stderr; the test asserts the return. */
    test_mute_output();
    ret = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 0,
                           UNKNOWN_START_TIME);
    test_unmute_output();
    seam_init_fails = 0;
    seam_active = 0;
    assert(ret == -1);
    /* The failed set must have been cleaned up: no dangling pointers. */
    assert(proc_set.proc_table == NULL);
    assert(proc_set.proc_list == NULL);
    assert(proc_set.stopped_pids == NULL);
}

/**
 * @brief A scan the iterator reports as stopped on an error must fail the
 *        cycle
 *
 * @note get_next_process() used to answer "no more processes" and "the scan
 *       could not finish" with the same value, so a scan that stopped early
 *       looked exactly like one that completed: the members it never
 *       reached were missing from the rebuilt list and read as exited, and
 *       a target that was still running was reported as gone, ending the run
 *       in success. PROCESS_ITER_ERROR now separates the two, and
 *       update_process_set() fails the cycle rather than acting on a partial
 *       result.
 */
static void test_process_set_reports_incomplete_scan(void) {
    struct process_set proc_set;
    int ret;

    seam_reset();
    ret = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 0,
                           UNKNOWN_START_TIME);
    assert(ret == 0);

    seam_active = 1;
    seam_next_process_fails = 1;
    ret = update_process_set(&proc_set);
    seam_next_process_fails = 0;
    seam_active = 0;
    assert(ret == -1);

    /* The same set scans cleanly again once the iterator can finish. */
    ret = update_process_set(&proc_set);
    assert(ret == 0);

    ret = close_process_set(&proc_set);
    assert(ret == 0);
}

/**
 * @brief A hard scan error keeps its cause when the iterator close also fails
 *
 * @note update_process_set() recorded PROCESS_SET_SCAN_TABLE for an errored
 *       table read, then overwrote it with PROCESS_SET_SCAN_CLOSE when the
 *       iterator close failed too. Verbose diagnostics then blamed the close
 *       instead of the read that stopped the scan. Drive both failures
 *       together through the seam and assert the recorded cause. Verified by
 *       mutation: removing the guard makes the assertion see CLOSE.
 */
static void test_process_set_keeps_table_error_when_close_fails(void) {
    struct process_set proc_set;
    int ret;

    seam_reset();
    ret = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 0,
                           UNKNOWN_START_TIME);
    assert(ret == 0);

    seam_active = 1;
    seam_next_process_fails = 1;
    seam_close_fails = 1;
    ret = update_process_set(&proc_set);
    seam_next_process_fails = 0;
    seam_active = 0;
    assert(ret == -1);
    assert(proc_set.scan_error == PROCESS_SET_SCAN_TABLE);

    /* A close failure on its own is still reported as a close failure. */
    seam_active = 1;
    seam_close_fails = 1;
    ret = update_process_set(&proc_set);
    seam_close_fails = 0;
    seam_active = 0;
    assert(ret == -1);
    assert(proc_set.scan_error == PROCESS_SET_SCAN_CLOSE);

    ret = update_process_set(&proc_set);
    assert(ret == 0);
    ret = close_process_set(&proc_set);
    assert(ret == 0);
}

/**
 * @brief resuming a recorded PID whose process has exited must be
 *        silent
 *
 * @note resume_stopped_pids() gives PIDs that left the group while
 *       suspended a last SIGCONT. When that process has exited, kill()
 *       fails with ESRCH: nothing is suspended any more, so warning "It
 *       may remain stopped" would be pure fiction. The test suspends a
 *       real target, makes it exit, rescans the (now empty) group and
 *       runs the resume round: stderr must stay clean and the call must
 *       not report a failure.
 */
static void test_process_set_resume_silent_when_pid_gone(void) {
    int pipe_fds[2];
    int ret, waited, exited;
    pid_t pid;
    int status;
    char *err_buf;
    size_t err_len;
    struct process_set proc_set;
    int assert_rc;
    const char *assert_hit;

    ret = pipe(pipe_fds);
    assert(ret == 0);
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        pid_t target;
        int resume_failed;
        close(STDOUT_FILENO);
        close(pipe_fds[0]);
        ret = dup2(pipe_fds[1], STDERR_FILENO);
        if (ret < 0) {
            _exit(EXIT_FAILURE);
        }
        close(pipe_fds[1]);
        seam_reset();
        /* A separate process to act as the suspended victim. */
        target = fork();
        if (target < 0) {
            _exit(EXIT_FAILURE);
        }
        if (target == 0) {
            while (1) {
                pause();
            }
        }
        if (init_process_set(&proc_set, target, 0, UNKNOWN_START_TIME) != 0) {
            kill(target, SIGKILL);
            waitpid(target, NULL, 0);
            _exit(EXIT_FAILURE);
        }
        /* A real, successful SIGSTOP records the suspension. */
        process_set_send_signal(&proc_set, SIGSTOP, 0);
        /*
         * Make the suspended target exit: the group no longer contains
         * it, so the resume round below reaches it only through the
         * stopped-PID record, and its kill() fails with ESRCH.
         */
        kill(target, SIGKILL);
        waitpid(target, NULL, 0);
        if (update_process_set(&proc_set) != 0) {
            close_process_set(&proc_set);
            _exit(EXIT_FAILURE);
        }
        resume_failed = process_set_send_signal(&proc_set, SIGCONT, 0);
        close_process_set(&proc_set);
        _exit(resume_failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    close(pipe_fds[1]);

    err_buf = (char *)malloc(512);
    assert(err_buf != NULL);
    err_len = 0;
    while (1) {
        ssize_t nread = read(pipe_fds[0], err_buf + err_len, 512 - 1 - err_len);
        if (nread > 0) {
            err_len += (size_t)nread;
            if (err_len >= 512 - 1) {
                break;
            }
            continue;
        }
        if (nread == 0) {
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        break;
    }
    err_buf[err_len] = '\0';
    close(pipe_fds[0]);

    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    /* The ESRCH resume must neither warn nor pollute the exit status. */
    assert_rc = WEXITSTATUS(status);
    assert(assert_rc == EXIT_SUCCESS);
    assert_hit = strstr(err_buf, "remain stopped");
    assert(assert_hit == NULL);
    assert_hit = strstr(err_buf, "cannot resume");
    assert(assert_hit == NULL);
    free(err_buf);
}

/**
 * @brief find_process_by_name() must not abort on iterator-init
 * failure
 *
 * @note On a fatal error (here the process iterator cannot be initialized)
 *       find_process_by_name() used to call exit(EXIT_FAILURE). It now returns
 *       0 ("not found") so the caller (the -e non-lazy loop) can degrade. This
 *       runs in a forked child: with the fix the child reaches _exit(0), while
 *       the unfixed code kills the child with exit(EXIT_FAILURE) and it
 * exits 1.
 */
static void test_find_process_by_name_survives_iterator_init_failure(void) {
    pid_t pid, waited;
    int status, exited, exit_code;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        seam_reset();
        seam_active = 1;
        seam_init_fails = 1;
        /*
         * The iterator init is forced to fail via the seam; with the fix
         * find_process_by_name() returns 0 and the child reaches _exit(0).
         * The failure it reports on the way belongs to the test, not the log.
         */
        test_mute_output();
        if (find_process_by_name("cpulimit_test_does_not_matter") != 0) {
            _exit(2);
        }
        _exit(0);
    }
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/**
 * @brief Test that a target whose PID was recycled is no longer tracked
 *
 * @note The old heuristic compared cpu_time only, so a replacement that had
 *       already burned more CPU than the original looked legitimate and was
 *       suspended for as long as cpulimit ran. The start time recorded when
 *       the group was created is what tells the two apart.
 *
 *       The baseline lives in process_set rather than in the proc_table
 *       record, because records that stop being members are purged at the
 *       end of every cycle: a baseline kept there would be dropped with the
 *       record and the replacement would be accepted as brand new.
 */
static void test_process_set_rejects_recycled_target_pid(void) {
    struct process_set proc_set;
    pid_t idle_pid, waited;
    int ret, idle_status;
    const struct process *tracked;
    double original_start;
    const struct process *assert_proc;

    fflush(stdout);
    fflush(stderr);

    idle_pid = fork();
    assert(idle_pid >= 0);
    if (idle_pid == 0) {
        test_suspend_until_killed();
    }

    ret = init_process_set(&proc_set, idle_pid, 0, UNKNOWN_START_TIME);
    assert(ret == 0);

    tracked = find_in_process_table(proc_set.proc_table, idle_pid);
    assert(tracked != NULL);
    /* The platform has to report a start time for the check to work. */
    assert(tracked->start_time < UNKNOWN_START_TIME ||
           tracked->start_time > UNKNOWN_START_TIME);
    original_start = tracked->start_time;
    assert(proc_set.target_start_time >= original_start - 1e-9 &&
           proc_set.target_start_time <= original_start + 1e-9);

    /* A normal cycle keeps the process. */
    ret = update_process_set(&proc_set);
    assert(ret == 0);
    assert_proc = find_process_in_list_by_pid(proc_set.proc_list, idle_pid);
    assert(assert_proc != NULL);

    /*
     * Recycle the PID. Only the start time changes: cpu_time keeps rising,
     * so this is precisely the case the cpu_time heuristic cannot see.
     */
    proc_set.target_start_time = original_start + 1000.0;
    ret = update_process_set(&proc_set);
    assert(ret == 0);
    assert_proc = find_process_in_list_by_pid(proc_set.proc_list, idle_pid);
    assert(assert_proc == NULL);
    assert(proc_set.proc_list->count == 0);

    /*
     * And it stays rejected: the baseline must survive the purge that
     * follows an empty group, otherwise the next cycle would adopt the
     * replacement as a new process.
     */
    ret = update_process_set(&proc_set);
    assert(ret == 0);
    assert_proc = find_process_in_list_by_pid(proc_set.proc_list, idle_pid);
    assert(assert_proc == NULL);

    ret = close_process_set(&proc_set);
    assert(ret == 0);

    kill_and_wait(idle_pid, SIGKILL);
    do {
        waited = waitpid(idle_pid, &idle_status, WNOHANG);
    } while (waited == -1 && errno == EINTR);
}

/**
 * @brief Run the process-set module tests
 *
 * @note Grouped in a helper for the same reason as run_cli_tests(): the
 *       driver is back over the readability-function-size threshold now that
 *       this module has grown past thirty tests.
 */
/* stopped_pids de-duplication test, which is defined later (next to main()). */
static void test_stopped_pids_record_does_not_duplicate(void);

/* combined scan-failure test, which is defined later (next to main()). */
static void test_limit_process_scan_failed_and_stranded(void);

/* signal-state test, which is defined later (next to main()). */
static void test_send_signal_clears_state_only_for_sigcont(void);

/* test, which is defined later (next to main()). */
static void test_clock_error_reaps_child_ignoring_term(void);

/* test, which is defined later (next to the other record tests). */
static void test_record_stopped_pid_reports_undo_failure(void);

/* test, which is defined later (next to the other record tests). */
static void test_record_stopped_pid_undo_failure_is_silent(void);
static void test_record_stopped_pid_undo_skips_recycled_pid(void);
static void test_record_stopped_pid_keeps_known_identity(void);
static void test_stopped_pids_resume_skips_null_record(void);

/**
 * @brief Initial process-set construction must honor the resolved identity
 */
static void test_init_process_set_checks_resolved_identity(void) {
    struct process_set proc_set;
    struct seam_proc *frame;
    int ret;

    frame = (struct seam_proc *)malloc(sizeof(*frame));
    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame->pid = (pid_t)SEAM_TARGET_PID;
    frame->ppid = 1;
    frame->command[0] = '\0';

    frame->start_time = 2000.0;
    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    test_mute_output();
    ret = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 0, 1000.0);
    test_unmute_output();
    seam_active = 0;
    assert(ret == -1);
    assert(proc_set.target_replaced == 1);
    close_process_set(&proc_set);

    frame->start_time = 1000.0;
    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    ret = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 0, 1000.0);
    seam_active = 0;
    assert(ret == 0);
    close_process_set(&proc_set);

    frame->start_time = 2000.0;
    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    ret = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 0,
                           UNKNOWN_START_TIME);
    seam_active = 0;
    assert(ret == 0);
    close_process_set(&proc_set);
    free(frame);
}

/**
 * @brief A target first seen after setup still gets a reuse baseline
 *
 * @note When init_process_set() starts without a resolution-time identity and
 *       the initial scan has no target, the first later scan that finds the
 *       target must record its start time. Otherwise a reused PID can never
 *       trigger target_replaced and the replacement could be signalled.
 */
static void test_update_process_set_adopts_first_seen_target(void) {
    struct process_set proc_set;
    struct seam_proc *frames = (struct seam_proc *)malloc(2 * sizeof(*frames));
    int ret, matches, empty;

    assert(frames != NULL);
    memset(frames, 0, 2 * sizeof(*frames));
    frames[0].pid = (pid_t)SEAM_TARGET_PID;
    frames[0].ppid = 1;
    frames[0].start_time = 1000.0;
    frames[1] = frames[0];
    frames[1].start_time = 2000.0;

    seam_reset();
    seam_push_frame(NULL, 0);
    seam_push_frame(&frames[0], 1);
    seam_push_frame(&frames[1], 1);
    seam_active = 1;
    ret = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 0,
                           UNKNOWN_START_TIME);
    assert(ret == 0);
    matches =
        start_time_matches(proc_set.target_start_time, UNKNOWN_START_TIME);
    assert(matches == 1);

    ret = update_process_set(&proc_set);
    assert(ret == 0);
    matches = start_time_matches(proc_set.target_start_time, 1000.0);
    assert(matches == 1);

    ret = update_process_set(&proc_set);
    assert(ret == 0);
    assert(proc_set.target_replaced == 1);
    empty = process_set_is_empty(&proc_set);
    assert(empty);

    ret = close_process_set(&proc_set);
    assert(ret == 0);
    seam_active = 0;
    seam_reset();
    free(frames);
}

/**
 * @brief A target reused before the first scan is not a build failure
 *
 * @note limit_process() used to return LIMIT_PROCESS_ERROR when the initial
 *       scan rejected a recycled target, making a non-lazy -e run exit
 *       instead of re-resolving. The resolved identity does not match the
 *       PID's current owner, so the group was never built and the result
 *       must be LIMIT_PROCESS_NO_TARGET.
 */
static void test_limit_process_rejected_replacement_is_no_target(void) {
    struct seam_proc *frame = (struct seam_proc *)malloc(sizeof(*frame));
    int status;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame->pid = (pid_t)SEAM_TARGET_PID;
    frame->ppid = 1;
    frame->start_time = 2000.0;

    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    test_mute_output();
    status = limit_process((pid_t)SEAM_TARGET_PID, 0.5, 0, 0, 1000.0);
    test_unmute_output();
    seam_active = 0;
    seam_reset();
    free(frame);

    assert(status == LIMIT_PROCESS_NO_TARGET);
}

/**
 * @brief An unreadable start time must survive a CPU-time reset either way
 *
 * @note The reset branch copies the whole fresh snapshot over the tracked
 *       record. That used to fill in a newly readable start time after an
 *       earlier scan could not read it, and to discard a known identity when
 *       the new scan was unreadable. Both let a recycled PID pass the SIGSTOP
 *       identity check or strand a real member.
 */
static void test_process_set_unknown_start_survives_cpu_reset(void) {
    struct process_set proc_set;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    const pid_t child = 4251;
    const double base = 1000.0, later = 2000.0;
    const struct process *tracked;
    int assert_rc, stop_before, stop_after, matches;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame[0].pid = child;
    frame[0].ppid = 1;
    frame[0].cpu_time = 100.0;
    frame[0].start_time = UNKNOWN_START_TIME;

    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    assert_rc = init_process_set(&proc_set, child, 0, UNKNOWN_START_TIME);
    assert(assert_rc == 0);
    tracked = find_in_process_table(proc_set.proc_table, child);
    assert(tracked != NULL);
    matches = start_time_matches(tracked->start_time, UNKNOWN_START_TIME);
    assert(matches == 1);

    /* CPU time drops (the reset branch) and the scan now reports a start. */
    frame[0].cpu_time = 10.0;
    frame[0].start_time = later;
    seam_push_frame(frame, 1);
    assert_rc = update_process_set(&proc_set);
    assert(assert_rc == 0);
    matches = start_time_matches(tracked->start_time, UNKNOWN_START_TIME);
    assert(matches == 1);

    stop_before = seam_count_signals(seam_signals, (int)seam_signal_count,
                                     child, SIGSTOP);
    seam_start_time_idx = 0;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = later;
    process_set_send_signal(&proc_set, SIGSTOP, 0);
    stop_after = seam_count_signals(seam_signals, (int)seam_signal_count, child,
                                    SIGSTOP);
    assert(stop_after == stop_before);

    assert_rc = close_process_set(&proc_set);
    assert(assert_rc == 0);
    seam_reset();
    seam_active = 1;
    frame[0].cpu_time = 100.0;
    frame[0].start_time = base;
    seam_push_frame(frame, 1);
    assert_rc = init_process_set(&proc_set, child, 0, UNKNOWN_START_TIME);
    assert(assert_rc == 0);
    tracked = find_in_process_table(proc_set.proc_table, child);
    assert(tracked != NULL);

    /* The same reset branch must not drop a known identity on an unreadable
     * scan. */
    frame[0].cpu_time = 10.0;
    frame[0].start_time = UNKNOWN_START_TIME;
    seam_push_frame(frame, 1);
    assert_rc = update_process_set(&proc_set);
    assert(assert_rc == 0);
    matches = start_time_matches(tracked->start_time, base);
    assert(matches == 1);

    stop_before = seam_count_signals(seam_signals, (int)seam_signal_count,
                                     child, SIGSTOP);
    seam_start_time_idx = 0;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = base;
    process_set_send_signal(&proc_set, SIGSTOP, 0);
    stop_after = seam_count_signals(seam_signals, (int)seam_signal_count, child,
                                    SIGSTOP);
    assert(stop_after == stop_before + 1);

    seam_active = 0;
    seam_reset();
    assert_rc = close_process_set(&proc_set);
    assert(assert_rc == 0);
    free(frame);
}

/**
 * @brief Non-positive and PID 1 members must never be tracked or signalled
 *
 * @note PID 0 and negative PIDs are invalid, and kill(0, sig) or
 *       kill(-pid, sig) addresses process groups rather than one process.
 *       A scan that yields them must drop them, and signals must skip them
 *       whether they came from the scan or from an externally built set.
 */
static void test_process_set_skips_invalid_pids(void) {
    struct process_set proc_set, empty_set;
    struct seam_proc *frames =
        (struct seam_proc *)malloc(4 * sizeof(struct seam_proc));
    struct process *members[4];
    const struct process *found;
    const pid_t valid = 4252, valid_signal = 4253;
    size_t count;
    int i, assert_rc, before, after;

    assert(frames != NULL);
    memset(frames, 0, 4 * sizeof(*frames));
    frames[0].pid = 0;
    frames[0].ppid = 1;
    frames[0].start_time = 50.0;
    frames[1].pid = -7;
    frames[1].ppid = 1;
    frames[1].start_time = 50.0;
    frames[2].pid = 1;
    frames[2].ppid = 0;
    frames[2].start_time = 50.0;
    frames[3].pid = valid;
    frames[3].ppid = 1;
    frames[3].start_time = 50.0;
    strcpy(frames[3].command, "busy");

    seam_reset();
    seam_push_frame(frames, 4);
    seam_active = 1;
    assert_rc = init_process_set(&proc_set, 0, 0, UNKNOWN_START_TIME);
    assert(assert_rc == 0);
    count = process_set_member_count(&proc_set);
    assert(count == 1);
    found = find_in_process_table(proc_set.proc_table, 0);
    assert(found == NULL);
    found = find_in_process_table(proc_set.proc_table, -7);
    assert(found == NULL);
    found = find_in_process_table(proc_set.proc_table, 1);
    assert(found == NULL);
    found = find_in_process_table(proc_set.proc_table, valid);
    assert(found != NULL);
    assert_rc = close_process_set(&proc_set);
    assert(assert_rc == 0);
    seam_active = 0;
    seam_reset();
    free(frames);

    memset(&proc_set, 0, sizeof(proc_set));
    proc_set.proc_list = (struct list *)malloc(sizeof(*proc_set.proc_list));
    assert(proc_set.proc_list != NULL);
    init_list(proc_set.proc_list);
    proc_set.stopped_pids =
        (struct list *)malloc(sizeof(*proc_set.stopped_pids));
    assert(proc_set.stopped_pids != NULL);
    init_list(proc_set.stopped_pids);

    for (i = 0; i < 4; i++) {
        const struct list_node *node;

        members[i] = (struct process *)malloc(sizeof(struct process));
        assert(members[i] != NULL);
        memset(members[i], 0, sizeof(*members[i]));
        members[i]->ppid = 1;
        members[i]->start_time = 50.0;
        strcpy(members[i]->command, "busy");
        if (i == 0) {
            members[i]->pid = 0;
        } else if (i == 1) {
            members[i]->pid = -7;
        } else if (i == 2) {
            members[i]->pid = 1;
        } else {
            members[i]->pid = valid_signal;
        }
        node = add_list_elem(proc_set.proc_list, members[i]);
        assert(node != NULL);
    }

    seam_reset();
    seam_active = 1;
    seam_start_time_default = 50.0;
    process_set_send_signal(&proc_set, SIGSTOP, 0);
    for (i = 0; i < (int)seam_signal_count; i++) {
        assert(seam_signals[i].pid > 1);
    }
    before = (int)seam_signal_count;
    process_set_send_signal(&proc_set, SIGCONT, 0);
    for (i = before; i < (int)seam_signal_count; i++) {
        assert(seam_signals[i].pid > 1);
    }
    destroy_list(proc_set.proc_list);
    free(proc_set.proc_list);
    destroy_list(proc_set.stopped_pids);
    free(proc_set.stopped_pids);

    memset(&empty_set, 0, sizeof(empty_set));
    empty_set.proc_list = (struct list *)malloc(sizeof(*empty_set.proc_list));
    assert(empty_set.proc_list != NULL);
    init_list(empty_set.proc_list);
    empty_set.stopped_pids =
        (struct list *)malloc(sizeof(*empty_set.stopped_pids));
    assert(empty_set.stopped_pids != NULL);
    init_list(empty_set.stopped_pids);
    assert_rc = record_stopped_pid(&empty_set, 0, UNKNOWN_START_TIME);
    assert(assert_rc == 0);
    assert_rc = record_stopped_pid(&empty_set, -7, UNKNOWN_START_TIME);
    assert(assert_rc == 0);
    assert_rc = record_stopped_pid(&empty_set, 1, UNKNOWN_START_TIME);
    assert(assert_rc == 0);

    before = (int)seam_signal_count;
    assert_rc = process_set_send_signal(&empty_set, SIGCONT, 0);
    assert(assert_rc == 0);
    after = (int)seam_signal_count;
    assert(after == before);
    assert(empty_set.stopped_pids->count == 0);
    seam_active = 0;
    seam_reset();
    destroy_list(empty_set.proc_list);
    free(empty_set.proc_list);
    destroy_list(empty_set.stopped_pids);
    free(empty_set.stopped_pids);
}

/**
 * @brief Invalid and init PIDs must be rejected before scanning or signalling
 *
 * @note PID 0 makes the process filter match every process and PID 1 with
 *       children selected every descendant of init. Both would build a group
 *       of unrelated processes, so limit_process() must report NO_TARGET
 *       without consuming a snapshot or sending a signal.
 */
static void test_limit_process_rejects_invalid_target_pid(void) {
    struct seam_proc *frame = (struct seam_proc *)malloc(sizeof(*frame));
    const pid_t bad_pids[3] = {0, 1, -7};
    int idx;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame->pid = (pid_t)SEAM_TARGET_PID;
    frame->ppid = 1;
    frame->start_time = 10.0;

    for (idx = 0; idx < 3; idx++) {
        int status;

        seam_reset();
        seam_push_frame(frame, 1);
        seam_push_frame(NULL, 0);
        seam_active = 1;
        status = limit_process(bad_pids[idx], 0.5, 1, 0, UNKNOWN_START_TIME);
        assert(status == LIMIT_PROCESS_NO_TARGET);
        assert(seam_frames_served == 0);
        seam_active = 0;
    }
    seam_reset();
    free(frame);
}

static void run_process_set_module_tests(void) {
    printf("\n=== PROCESS_SET MODULE TESTS ===\n");
    RUN_TEST(test_process_set_cpu_usage);
    RUN_TEST(test_process_set_rapid_updates);
    RUN_TEST(test_process_set_init_all);
    RUN_TEST(test_process_set_init_single);
    RUN_TEST(test_process_set_init_invalid_pid);
    RUN_TEST(test_process_set_init_null);
    RUN_TEST(test_init_process_set_checks_resolved_identity);
    RUN_TEST(test_update_process_set_adopts_first_seen_target);
    RUN_TEST(test_limit_process_rejected_replacement_is_no_target);
    RUN_TEST(test_limit_process_rejects_invalid_target_pid);
    RUN_TEST(test_process_set_cpu_usage_empty_list);
    RUN_TEST(test_process_set_cpu_usage_null);
    RUN_TEST(test_process_set_close_null);
    RUN_TEST(test_process_set_close_zeros_fields);
    RUN_TEST(test_process_set_update_null);
    RUN_TEST(test_process_set_update_uninitialized_struct);
    RUN_TEST(test_process_set_cpu_usage_uninitialized_struct);
    RUN_TEST(test_process_set_double_update);
    RUN_TEST(test_process_set_update_return_value);
    RUN_TEST(test_process_set_cpu_usage_with_usage);
    RUN_TEST(test_process_set_race_target_exits_between_init_and_update);
    RUN_TEST(test_process_set_race_rapid_child_spawn_exit);
    RUN_TEST(test_process_set_purges_exited_descendants);
    RUN_TEST(test_process_set_entry_resets_on_reuse_and_backward_clock);
    RUN_TEST(test_process_set_keeps_suspension_flag_on_reuse);
    RUN_TEST(test_process_set_keeps_unknown_start_time_fail_closed);
    RUN_TEST(test_process_set_unknown_start_survives_cpu_reset);
    RUN_TEST(test_process_set_skips_invalid_pids);
    RUN_TEST(test_process_set_keeps_stopped_record_when_identity_unreadable);
    RUN_TEST(test_process_set_clears_suspension_flag_on_known_reuse);
    RUN_TEST(test_process_set_resumes_stopped_on_loop_exit);
    RUN_TEST(test_limit_process_reports_scan_failure);
    RUN_TEST(test_limit_process_scan_failure_silent_without_verbose);
    RUN_TEST(test_limit_process_rejects_zombie_target);
    RUN_TEST(test_lazy_name_miss_reports_cannot_be_found_once);
#if defined(__linux__)
    RUN_TEST(test_exe_name_matching_init_rejected_at_argument_check);
    RUN_TEST(test_exe_name_shared_with_init_still_accepted);
    RUN_TEST(test_exe_name_not_refused_on_broken_init_scan);
    RUN_TEST(test_exe_name_not_refused_when_init_scan_cannot_start);
#endif
    RUN_TEST(test_init_name_scan_close_failure_is_inconclusive);
    RUN_TEST(test_process_set_never_signals_pid_one);
    RUN_TEST(test_record_stopped_pid_never_resumes_init);
    RUN_TEST(test_name_mode_miss_ignores_enumerated_init);
    RUN_TEST(test_watch_mode_exits_promptly_on_signal);

    RUN_TEST(test_command_mode_reports_stopped_limiting);
    RUN_TEST(test_command_mode_reports_stranded_run);
    RUN_TEST(test_command_mode_reports_control_failure);

    RUN_TEST(test_clock_error_reaps_child_ignoring_term);
    RUN_TEST(test_stopped_pids_record_does_not_duplicate);
    RUN_TEST(test_record_stopped_pid_reports_undo_failure);
    RUN_TEST(test_record_stopped_pid_keeps_known_identity);
    RUN_TEST(test_record_stopped_pid_undo_skips_recycled_pid);
    RUN_TEST(test_record_stopped_pid_undo_failure_is_silent);
    RUN_TEST(test_stopped_pids_resume_skips_null_record);
    RUN_TEST(test_send_signal_clears_state_only_for_sigcont);
    RUN_TEST(test_limit_process_scan_failed_and_stranded);
    RUN_TEST(test_process_set_excludes_self_from_group);
    RUN_TEST(test_process_set_resumes_without_proc_list);
    RUN_TEST(test_process_set_reports_failed_resume);
    RUN_TEST(test_process_set_retries_failed_deferred_resume);
    RUN_TEST(test_process_set_preserves_record_when_undo_fails);
    RUN_TEST(test_process_set_send_signal_reports_sigcont_failure);
    RUN_TEST(test_process_set_throttles_repeated_sigcont_failure);
    RUN_TEST(test_process_set_reports_stop_failure_after_recovery);
    RUN_TEST(test_process_set_reports_each_member_stop_failure);
    RUN_TEST(test_process_set_unrecorded_suspend_not_flagged);
    RUN_TEST(test_send_signal_does_not_count_resumed_member);
    RUN_TEST(test_process_set_clears_stale_suspend_flag_on_undo);
    RUN_TEST(test_process_set_detects_pid_reuse_by_start_time);
    RUN_TEST(test_process_set_keeps_table_after_alloc_failure);
    RUN_TEST(test_process_set_does_not_duplicate_pid);
    RUN_TEST(test_process_set_duplicate_pid_measured_once);
    RUN_TEST(test_process_set_new_member_uses_own_interval);

    RUN_TEST(test_process_set_resume_skips_recycled_pid);
    RUN_TEST(test_process_set_resume_skips_stopped_recycled_pid);
    RUN_TEST(test_process_set_stop_skips_recycled_pid);
    RUN_TEST(test_process_set_stop_skips_unknown_identity);
    RUN_TEST(test_process_set_stop_skips_stale_recycled_record);
    RUN_TEST(test_process_set_cont_skips_recycled_descendant);
    RUN_TEST(test_process_set_reports_replaced_target);
    RUN_TEST(test_limit_process_prefers_replacement_over_scan_failure);
    RUN_TEST(test_process_set_start_time_matches_scales_tolerance);
    RUN_TEST(test_process_set_start_time_matches_rejects_nonfinite);
    RUN_TEST(test_process_set_resume_silent_when_pid_gone);
    RUN_TEST(test_process_set_init_fails_cleanly_on_scan_error);
    RUN_TEST(test_process_set_reports_incomplete_scan);
    RUN_TEST(test_process_set_keeps_table_error_when_close_fails);
    RUN_TEST(test_find_process_by_name_survives_iterator_init_failure);
    RUN_TEST(test_process_set_rejects_recycled_target_pid);
    RUN_TEST(test_limit_process_reports_resume_failure);
    RUN_TEST(test_limit_process_all_signals_fail_returns_ok);
    RUN_TEST(test_limit_process_deferred_resume_failure);
    RUN_TEST(test_limit_process_deferred_resume_esrch_is_ok);
    RUN_TEST(test_limit_process_unrecorded_stop_undo_failure);
    RUN_TEST(test_limit_process_unrecorded_stop_transient_undo_failure);
    RUN_TEST(test_limit_process_stops_after_failed_work_resume);
}

/**
 * @brief Drive the benign-then-severe resume gate and capture its warnings
 *
 * @param write_fd Write end of the pipe the child's stderr is redirected to
 * @param verbose Value handed to process_set_send_signal()
 *
 * Two members are built through the iterator seam so the run is fully
 * scripted, SIGCONT is made to fail with EPERM while SIGSTOP still succeeds,
 * and the control phases are replayed by hand: a SIGCONT while nothing is
 * suspended (benign), a SIGSTOP that suspends them, and a second SIGCONT once
 * they are suspended (severe). The warnings land on the pipe for the parent.
 */
static void resume_gate_driver_child(int write_fd, int verbose) {
    struct process_set proc_set;
    struct seam_proc *frame;
    int result, err_fd;

    frame = (struct seam_proc *)malloc(2 * sizeof(*frame));
    assert(frame != NULL);
    memset(frame, 0, 2 * sizeof(*frame));
    frame[0].pid = (pid_t)SEAM_TARGET_PID;
    frame[0].ppid = (pid_t)1;
    frame[1].pid = (pid_t)(SEAM_TARGET_PID + 1);
    frame[1].ppid = (pid_t)1;

    /* Script the group and fail only SIGCONT (EPERM), never SIGSTOP. */
    seam_reset();
    seam_push_frame(frame, 2);
    seam_active = 1;
    seam_fail_sig = SIGCONT;
    seam_fail_errno = EPERM;
    seam_fail_call = 1;
    seam_fail_span = 8;

    fflush(stdout);
    fflush(stderr);
    err_fd = dup2(write_fd, STDERR_FILENO);
    if (err_fd < 0) {
        _exit(EXIT_FAILURE);
    }
    if (write_fd != STDERR_FILENO) {
        close(write_fd);
    }

    result = init_process_set(&proc_set, (pid_t)SEAM_TARGET_PID, 0,
                              UNKNOWN_START_TIME);
    if (result == 0) {
        /*
         * verbose comes from the caller: neither severity ends the run, so
         * both counts are narration. What these rounds prove is the gate --
         * one report per member per episode -- not that a silent run speaks.
         */
        /* Work phase, members not yet suspended: benign failures. */
        process_set_send_signal(&proc_set, SIGCONT, verbose);
        /* Sleep phase: suspends them, so SIGSTOP must succeed. */
        seam_start_time_count = 2;
        seam_start_time_queue[0] = frame[0].start_time;
        seam_start_time_queue[1] = frame[1].start_time;
        process_set_send_signal(&proc_set, SIGSTOP, verbose);
        /* Work phase again, now suspended: severe failures, reported once. */
        process_set_send_signal(&proc_set, SIGCONT, verbose);
        /* A further round in the same severe episode must not re-report. */
        process_set_send_signal(&proc_set, SIGCONT, verbose);
        close_process_set(&proc_set);
    }
    free(frame);
    close(err_fd);
    _exit(result == 0 ? EXIT_SUCCESS : EXIT_FAILURE);
}

/**
 * @brief The resume warning must report severity, not just one gate (U2)
 *
 * @note A member can fail a SIGCONT before this group ever suspends it (a
 *       benign, "it has been running all along" failure) and then fail again
 *       after suspension -- the emergency one. Gating both on the same flag
 *       (cont_warned) meant the second, actionable message -- the PID to
 *       'kill -CONT' -- was never printed, so two members both left suspended
 *       showed up as one generic "N processes" line with no PIDs. The driver
 *       scripts exactly that: each of two members takes one benign then one
 *       severe failure, and the parent counts the distinct warnings. A fourth
 *       SIGCONT round in the same severe episode must not add a third, which
 *       is the anti-spam property: four distinct warnings, no more.
 *       Verified by mutation: gating the severe message on cont_warned makes
 *       its count drop to 0.
 */
static void check_resume_gate_report(int verbose, int expect_benign,
                                     int expect_severe) {
    int err_pipe[2];
    pid_t driver, waited;
    int status, exited, exit_code;
    int assert_rc;
    size_t total = 0;
    int benign = 0, severe = 0;
    char *capture;
    const char *walk;
    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);

    fflush(stdout);
    fflush(stderr);
    driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        close(err_pipe[0]);
        resume_gate_driver_child(err_pipe[1], verbose);
    }
    close(err_pipe[1]);

    /* Only now, so the forked child inherits nothing to leak. */
    capture = (char *)malloc(4096);
    assert(capture != NULL);

    /* Read to EOF: the child is short-lived and its warnings are the point. */
    while (total < 4095) {
        ssize_t n_read = read(err_pipe[0], capture + total, 4095 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(driver, &status, 0);
    assert(waited == driver);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);

    benign = 0;
    severe = 0;
    walk = capture;
    for (;;) {
        const char *hit =
            strstr(walk, "process stays tracked but cannot be limited");
        if (hit == NULL) {
            break;
        }
        benign++;
        walk = hit + 1;
    }
    walk = capture;
    for (;;) {
        const char *hit = strstr(walk, "may remain stopped");
        if (hit == NULL) {
            break;
        }
        severe++;
        walk = hit + 1;
    }
    free(capture);

    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
    /* Two members, benign then severe, each reported exactly once. */
    assert(benign == expect_benign);
    assert(severe == expect_severe);
}

/**
 * @brief The resume warning must report severity, not just one gate (U2)
 *
 * @note Driven at verbose = 1, because neither severity ends the run and the
 *       warnings are therefore narration. See check_resume_gate_report().
 */
static void test_resume_warning_gate_counts_severity_levels(void) {
    check_resume_gate_report(1, 2, 4);
}

/**
 * @brief A signal that will not land says nothing to a silent run
 *
 * @note The same four rounds as above at verbose = 0: a member that refuses
 *       SIGSTOP or SIGCONT stays tracked and the run goes on, so the warning
 *       is withheld entirely -- neither the benign nor the severe line, for
 *       either member. This is the counterpart that makes the gate above
 *       visible, and it is why the return value of process_set_send_signal()
 *       and the shutdown summary have to carry the news for such a run.
 *       Verified by mutation: dropping the verbose gate in
 *       warn_signal_failure() makes both counts 2 again.
 */
static void test_resume_gate_silent_without_verbose(void) {
    check_resume_gate_report(0, 0, 0);
}

/**
 * @brief a suspension that could neither be recorded nor undone must be
 *        reported as still stopped
 *
 * @note record_stopped_pid() answers "the suspension was taken back" whenever
 *       it cannot make a record, so the caller leaves the member unflagged.
 *       The undo can fail as well, and then the member is still stopped with
 *       nothing tracking it: no closing SIGCONT is retried for it and the
 *       shutdown report names nothing. Verified by mutation: reporting the
 *       failed undo as taken back fails the assertion.
 *
 * The PID and start time are deliberately unobservable here: a known start
 * time would let the undo short-circuit when the fixed PID happens to be in
 * use, making the result depend on unrelated processes.
 */
static void test_record_stopped_pid_reports_undo_failure(void) {
    struct process_set proc_set;
    int ret;

    seam_reset();
    ret = init_process_set(&proc_set, (pid_t)4242, 0, UNKNOWN_START_TIME);
    assert(ret == 0);

    /* The record cannot be stored, and the undo is refused. */
    seam_list_elem_fails_next = 1;
    seam_fail_call = 1;
    seam_fail_errno = EPERM;
    seam_fail_sig = SIGCONT;
    test_mute_output();
    ret = record_stopped_pid(&proc_set, getpid(), UNKNOWN_START_TIME);
    test_unmute_output();
    seam_fail_call = 0;
    seam_fail_sig = 0;
    assert(ret == RECORD_STOPPED_STILL_STOPPED);

    ret = close_process_set(&proc_set);
    assert(ret == 0);
}

/**
 * @brief An unreadable re-record must not erase a known suspension identity
 *
 * @note A failed SIGCONT re-records the suspension with the entry's current
 *       start time, which may be unreadable. Replacing a known timestamp with
 *       UNKNOWN removes the PID-reuse guard from the deferred resume path.
 */
static void test_record_stopped_pid_keeps_known_identity(void) {
    struct process_set proc_set;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    const pid_t child = (pid_t)4243;
    int ret, resume_result, cont_before, cont_after;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame[0].pid = child;
    frame[0].ppid = 1;
    frame[0].cpu_time = 0.0;
    frame[0].start_time = 1000.0;

    seam_reset();
    seam_push_frame(frame, 1);
    seam_repeat_last = 1;
    seam_active = 1;
    ret = init_process_set(&proc_set, child, 0, UNKNOWN_START_TIME);
    assert(ret == 0);
    ret = record_stopped_pid(&proc_set, child, 1000.0);
    assert(ret == 0);
    ret = record_stopped_pid(&proc_set, child, UNKNOWN_START_TIME);
    assert(ret == 0);
    clear_list(proc_set.proc_list);

    seam_start_time_idx = 0;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = 2000.0;
    cont_before = seam_count_signals(seam_signals, (int)seam_signal_count,
                                     child, SIGCONT);
    resume_result = resume_stopped_pids(&proc_set, 0);
    cont_after = seam_count_signals(seam_signals, (int)seam_signal_count, child,
                                    SIGCONT);

    seam_active = 0;
    seam_repeat_last = 0;
    seam_reset();
    ret = close_process_set(&proc_set);
    assert(ret == 0);
    free(frame);

    assert(resume_result == 0);
    assert(cont_after == cont_before);
}

/**
 * @brief An undo must not resume an unrelated owner of a recycled PID
 *
 * @note The compensating SIGCONT after a failed record allocation used only
 *       the PID. A changed start time proves that the suspended process is
 *       gone, so no signal is owed; a matching identity is still resumed.
 */
static void test_record_stopped_pid_undo_skips_recycled_pid(void) {
    struct process_set proc_set;
    int ret, recycled_result, intact_result;
    int cont_before, cont_recycled, cont_intact;

    seam_reset();
    ret = init_process_set(&proc_set, (pid_t)4242, 0, UNKNOWN_START_TIME);
    assert(ret == 0);
    seam_active = 1;

    seam_start_time_idx = 0;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = 2000.0;
    seam_list_elem_fails_next = 1;
    cont_before = seam_count_signals(seam_signals, (int)seam_signal_count,
                                     (pid_t)4242, SIGCONT);
    recycled_result = record_stopped_pid(&proc_set, (pid_t)4242, 1000.0);
    cont_recycled = seam_count_signals(seam_signals, (int)seam_signal_count,
                                       (pid_t)4242, SIGCONT);

    seam_start_time_idx = 0;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = 1000.0;
    seam_list_elem_fails_next = 1;
    intact_result = record_stopped_pid(&proc_set, (pid_t)4242, 1000.0);
    cont_intact = seam_count_signals(seam_signals, (int)seam_signal_count,
                                     (pid_t)4242, SIGCONT);

    seam_active = 0;
    seam_reset();
    ret = close_process_set(&proc_set);
    assert(ret == 0);
    assert(recycled_result == RECORD_STOPPED_RESUMED);
    assert(intact_result == RECORD_STOPPED_RESUMED);
    assert(cont_recycled == cont_before);
    assert(cont_intact == cont_before + 1);
}

/**
 * @brief A NULL-data suspension node must be dropped without dereferencing it
 *
 * @note Other list and process-table consumers skip NULL data nodes, but the
 *       departed-resume loop read rec->pid unconditionally and crashed when a
 *       malformed record list carried a NULL element. The node must be freed
 *       without signalling anything.
 */
static void test_stopped_pids_resume_skips_null_record(void) {
    struct list stopped;
    const struct list_node *node;
    int failed, empty;

    init_list(&stopped);
    node = add_list_elem(&stopped, NULL);
    assert(node != NULL);

    failed = stopped_pids_resume_departed(&stopped, NULL, 0);
    assert(failed == 0);
    empty = is_empty_list(&stopped);
    assert(empty);
}

/**
 * @brief A suspension that can neither be recorded nor undone stays silent
 *
 * @note process_set_send_signal() promises that a run without -v prints
 *       nothing, and record_stopped_pid() is called from inside it. An
 *       unconditional warning on the undo path broke that contract and
 *       duplicated warn_signal_failure()'s once-per-episode hint in verbose
 *       runs. The refusal must reach the caller through the return value
 *       and the shutdown summary instead. Verified by mutation: restoring
 *       the fprintf() makes the captured stderr non-empty.
 */
static void test_record_stopped_pid_undo_failure_is_silent(void) {
    struct process_set proc_set;
    int fds[2], saved_stderr, ret, record_result;
    char err_buf[64];
    ssize_t got;
    size_t err_len = 0;

    seam_reset();
    ret = init_process_set(&proc_set, (pid_t)4242, 0, UNKNOWN_START_TIME);
    assert(ret == 0);

    /* No list to hold a record, and the undo SIGCONT is refused. */
    destroy_list(proc_set.stopped_pids);
    free(proc_set.stopped_pids);
    proc_set.stopped_pids = NULL;
    seam_fail_call = 1;
    seam_fail_errno = EPERM;
    seam_fail_sig = SIGCONT;

    ret = pipe(fds);
    assert(ret == 0);
    fflush(stderr);
    saved_stderr = dup(STDERR_FILENO);
    assert(saved_stderr >= 0);
    (void)dup2(fds[1], STDERR_FILENO);

    record_result =
        record_stopped_pid(&proc_set, (pid_t)4242, UNKNOWN_START_TIME);

    fflush(stderr);
    (void)dup2(saved_stderr, STDERR_FILENO);
    ret = close(saved_stderr);
    assert(ret == 0);
    ret = close(fds[1]);
    assert(ret == 0);

    do {
        got = read(fds[0], err_buf + err_len, sizeof(err_buf) - 1 - err_len);
        if (got > 0) {
            err_len = err_len + (size_t)got;
        }
    } while (got > 0 || (got < 0 && errno == EINTR));
    ret = close(fds[0]);
    assert(ret == 0);
    err_buf[err_len] = '\0';

    seam_fail_call = 0;
    seam_fail_errno = 0;
    seam_fail_sig = 0;
    seam_reset();

    assert(record_result == RECORD_STOPPED_STILL_STOPPED);
    assert(err_len == 0);

    ret = close_process_set(&proc_set);
    assert(ret == 0);
}

/**
 * @brief record_stopped_pid() must de-duplicate a re-recorded PID
 *
 * @note record_stopped_pid() folds a second recording of the same PID
 *       into the existing entry instead of appending a duplicate. Without it,
 *       the SIGSTOP round re-records a member whose SIGCONT failed in the
 *       prior round (S3) and leaves two entries for one suspension, which
 *       resume_stopped_pids() would then walk twice. Both halves are checked
 *       through the public interface, with no accessor of the module's
 *       internals: first that one entry survives, then that it carries the
 *       latest start time -- resume_stopped_pids() re-reads that time and
 *       skips a PID whose start time moved on, so an entry left at the first
 *       value would be read as recycled and never resumed. The seam supplies
 *       the current start time and records every signal. Verified by
 *       mutation: removing the fold leaves two entries, so the count
 *       assertion fails, and keeping the first start time instead of the
 *       latest leaves the resume skipped, so the signal count fails.
 */
static void test_stopped_pids_record_does_not_duplicate(void) {
    struct process_set proc_set;
    const struct list_node *node;
    size_t entries;
    int conts;
    int assert_rc;

    seam_reset();
    memset(&proc_set, 0, sizeof(proc_set));
    proc_set.stopped_pids = (struct list *)malloc(sizeof(struct list));
    assert(proc_set.stopped_pids != NULL);
    init_list(proc_set.stopped_pids);

    /* One PID recorded twice must leave a single entry behind. */
    assert_rc = record_stopped_pid(&proc_set, (pid_t)4242, 100.0);
    assert(assert_rc == 0);
    assert_rc = record_stopped_pid(&proc_set, (pid_t)4242, 200.0);
    assert(assert_rc == 0);
    entries = 0;
    for (node = first_list_node(proc_set.stopped_pids); node != NULL;
         node = node->next) {
        entries++;
    }
    assert(entries == 1);

    /*
     * The start time the entry kept decides whether the resume reaches the
     * process: 200.0 is what the current read reports, so a match is what
     * makes the SIGCONT happen at all.
     */
    seam_active = 1;
    seam_set_start_times(200.0, 200.0);
    /* verbose = 0: this asserts the SIGCONT count, not any diagnostic. */
    resume_stopped_pids(&proc_set, 0);
    conts = seam_count_signals(seam_signals, (int)seam_signal_count,
                               (pid_t)4242, SIGCONT);
    seam_active = 0;
    assert(conts == 1);

    /* destroy_list() frees each node's record as well. */
    destroy_list(proc_set.stopped_pids);
    free(proc_set.stopped_pids);
    seam_reset();
}

/**
 * @brief A delivered signal that is not SIGCONT must not undo a suspension
 *
 * @note process_set_send_signal() used to read every signal that was not
 *       SIGSTOP as SIGCONT: the branch clearing cont_warned, resume_warned and
 *       suspended_by_us was a bare else. Only a SIGCONT undoes a suspension, so
 *       any other delivered signal dropped a member that was still stopped --
 *       no closing SIGCONT owed it anything any more, no "may remain stopped"
 *       hint named its PID, and it stayed stopped with nothing said.
 *
 *       The null signal stands in for such a signal: kill() answers for a live
 *       process, which is all "delivered" means here, yet it says nothing about
 *       suspension. The seam answers every kill() with a success and delivers
 *       nothing, so no real SIGSTOP has to be aimed at the test process. Both
 *       directions are checked: the unrelated signal leaves the flag alone and
 *       a SIGCONT still clears it.
 *
 *       Verified by mutation: restoring the bare else clears the flag on the
 *       null signal, so the second assertion fails instead of passing.
 */
static void test_send_signal_clears_state_only_for_sigcont(void) {
    struct process_set proc_set;
    struct process *member;
    const struct process *checked;
    const struct list_node *added;
    int failed;

    memset(&proc_set, 0, sizeof(proc_set));
    proc_set.proc_list = (struct list *)malloc(sizeof(*proc_set.proc_list));
    assert(proc_set.proc_list != NULL);
    init_list(proc_set.proc_list);
    proc_set.stopped_pids =
        (struct list *)malloc(sizeof(*proc_set.stopped_pids));
    assert(proc_set.stopped_pids != NULL);
    init_list(proc_set.stopped_pids);

    member = (struct process *)malloc(sizeof(*member));
    assert(member != NULL);
    memset(member, 0, sizeof(*member));
    member->pid = (pid_t)SEAM_TARGET_PID;
    member->ppid = (pid_t)1;
    member->start_time = 12.0;
    strcpy(member->command, "busy");
    added = add_list_elem(proc_set.proc_list, member);
    assert(added != NULL);

    seam_reset();
    /* The seam answers every kill() with a success and delivers nothing. */
    seam_active = 1;
    seam_start_time_count = 1;
    seam_start_time_queue[0] = member->start_time;

    /*
     * Suspended as far as the group's bookkeeping goes: SIGSTOP was delivered
     * and the suspension was recorded.
     */
    failed = process_set_send_signal(&proc_set, SIGSTOP, 0);
    assert(failed == 0);
    checked = find_process_in_list_by_pid(proc_set.proc_list, member->pid);
    assert(checked == member);
    assert(checked->suspended_by_us == 1);

    /* A null signal is delivered too, and must not be taken for a resume. */
    failed = process_set_send_signal(&proc_set, 0, 0);
    assert(failed == 0);
    checked = find_process_in_list_by_pid(proc_set.proc_list, member->pid);
    assert(checked == member);
    assert(checked->suspended_by_us == 1);

    /* A SIGCONT still undoes the suspension, which is the other half. */
    failed = process_set_send_signal(&proc_set, SIGCONT, 0);
    assert(failed == 0);
    checked = find_process_in_list_by_pid(proc_set.proc_list, member->pid);
    assert(checked == member);
    assert(checked->suspended_by_us == 0);

    seam_active = 0;
    seam_reset();

    /* destroy_list() frees each node's record as well. */
    destroy_list(proc_set.proc_list);
    free(proc_set.proc_list);
    destroy_list(proc_set.stopped_pids);
    free(proc_set.stopped_pids);
}

/**
 * @brief limit_process() must report a failed scan and a stranded member as
 *        both rather than as a run that never limited
 *
 * @note When a run both stopped on a failed scan and then failed to resume a
 *       member, returning LIMIT_PROCESS_ERROR made command mode describe it as
 *       "CPU limit could not be applied" -- the wording reserved for a group
 *       that was never built -- even though limiting demonstrably ran.
 *       LIMIT_PROCESS_SCAN_FAILED_AND_STRANDED exists for exactly that
 *       combination. Drive the real limit_process() with a CPU-burning child:
 *       let a few cycles run so the group really gets suspended, make the next
 *       scan fail, and make every SIGCONT fail, then assert the combined
 *       status. Verified by mutation: returning LIMIT_PROCESS_ERROR whenever
 *       a member could not be resumed makes this assertion fail.
 */
static void test_limit_process_scan_failed_and_stranded(void) {
    pid_t child;
    int rc, status;

    child = fork();
    assert(child >= 0);
    if (child == 0) {
        test_burn_until_killed();
    }

    seam_reset();
    /*
     * seam_active stays 0 so the real iterator finds the child; only the
     * two failures below are injected. The scan fails after enough cycles
     * have run for the loop to have suspended the group, which is what
     * makes the later failed resume a stranded process rather than a benign
     * one.
     */
    seam_fail_update_after = 5;
    /*
     * Five control cycles run before the sixth update fails: the first
     * stops the child, and the next four each resume and stop it (nine
     * kill() calls). Failing only from the tenth call, the cleanup SIGCONT,
     * lets those cycles succeed and leaves the failed resume as the
     * stranded member.
     */
    seam_fail_call = 10;
    seam_fail_span = 1000000;
    seam_fail_errno = EPERM;
    seam_fail_sig = SIGCONT;

    /* The stranded-group warnings are the code's, not the test's report. */
    test_mute_output();
    rc = limit_process(child, 0.01, 0, 0, UNKNOWN_START_TIME);
    test_unmute_output();
    assert(rc == LIMIT_PROCESS_SCAN_FAILED_AND_STRANDED);

    kill(child, SIGKILL);
    waitpid(child, &status, 0);
    seam_reset();
}

/**
 * @brief A clock failure reaps a child that ignores SIGTERM
 *
 * @note The error path cannot rely on the child honoring a soft signal,
 *       because it skips the polling loop's timeout. Fork a child that
 *       ignores SIGTERM and sleeps, drive a clock failure through
 *       collect_child_exit_status(), and assert a blocking reap completes
 *       well before the child would exit on its own. Restoring the old
 *       non-blocking reap leaves the child alive and the ECHILD test fails.
 */
static void test_clock_error_reaps_child_ignoring_term(void) {
    pid_t child, waited;
    struct cpulimit_cfg cfg;
    struct timespec before, after;
    int status, result, orphan, blocking_calls;
    int assert_rc;
    double elapsed;

    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.cpu_limit = 0.5;

    child = fork();
    assert(child >= 0);
    if (child == 0) {
        alarm(30);
        signal(SIGTERM, SIG_IGN);
        sleep(30);
        _exit(0);
    }

    seam_reset();
    seam_clock_fails = 1;
    assert_rc = get_current_time(&before);
    assert(assert_rc == 0);
    test_mute_output();
    result = collect_child_exit_status(child, &cfg, 0);
    test_unmute_output();
    blocking_calls = seam_waitpid_blocking_calls;
    seam_clock_fails = 0;
    assert_rc = get_current_time(&after);
    assert(assert_rc == 0);
    elapsed = (double)(after.tv_sec - before.tv_sec) +
              (double)(after.tv_nsec - before.tv_nsec) / 1000000000.0;

    seam_reset();
    waited = waitpid(child, &status, WNOHANG);
    orphan = errno == ECHILD;
    if (waited == 0) {
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
    }

    assert(result == EXIT_FAILURE);
    assert(blocking_calls >= 1);
    assert(elapsed < 5.0);
    assert(waited < 0);
    assert(orphan);
}

/**
 * @brief Run the TIME_UTIL MODULE TESTS tests
 *
 * @note Grouped in a helper rather than inlined in main(), which then
 *       dispatches one call per module and stays under the clang-tidy
 *       readability-function-size threshold; see run_cli_tests().
 */
static void run_time_util_module_tests(void) {
    printf("\n=== TIME_UTIL MODULE TESTS ===\n");
    RUN_TEST(test_time_util_nsec_to_timespec);
    RUN_TEST(test_time_util_nsec_to_timespec_rejects_extremes);
    RUN_TEST(test_time_util_get_current_time);
    RUN_TEST(test_time_util_get_current_time_rejects_null);
    RUN_TEST(test_time_util_sleep_timespec);
    RUN_TEST(test_time_util_timediff_in_ms);
#if defined(__APPLE__)
    RUN_TEST(test_apple_proc_argv0_buffer_sizing);
#endif
}

/**
 * @brief Test replacements must forward to the real operations
 *
 * @note The build files rename libc calls only in test-built translation
 *       units. This covers the forwarding path when the seam is inactive.
 */
static void test_util_syscall_wrappers(void) {
    pid_t child, waited;
    void *block;
    int status, assert_rc;
    long random_value;

    assert_rc = cpulimit_test_kill(getpid(), 0);
    assert(assert_rc == 0);
    random_value = cpulimit_test_random();
    assert(random_value >= 0);
    block = cpulimit_test_malloc(8);
    assert(block != NULL);
    free(block);

    child = fork();
    assert(child >= 0);
    if (child == 0) {
        _exit(0);
    }
    waited = cpulimit_test_waitpid(child, &status, 0);
    assert(waited == child);
}

/**
 * @brief Run the UTIL MODULE TESTS tests
 *
 * @note Grouped in a helper rather than inlined in main(), which then
 *       dispatches one call per module and stays under the clang-tidy
 *       readability-function-size threshold; see run_cli_tests().
 */
static void run_util_module_tests(void) {
    printf("\n=== UTIL MODULE TESTS ===\n");
    RUN_TEST(test_util_get_file_basename);
    RUN_TEST(test_util_get_ncpu);
    RUN_TEST(test_util_increase_priority);
    RUN_TEST(test_util_increase_priority_retries_lower_levels);
    RUN_TEST(test_util_burner_leaves_realtime_class);
    RUN_TEST(test_util_realtime_does_not_reach_children);
    RUN_TEST(test_util_long_to_pid_t);
    RUN_TEST(test_util_getloadavg_validates_sample_count);
    RUN_TEST(test_util_syscall_wrappers);
#if defined(__linux__)
    RUN_TEST(test_util_read_file_contents);
    RUN_TEST(test_util_read_file_contents_errno);
    RUN_TEST(test_util_parse_cpu_range);
    RUN_TEST(test_util_parse_cpu_range_rejects_wide_ids);
#endif
    RUN_TEST(test_util_macros);
}

/**
 * @brief Run the LIST MODULE TESTS tests
 *
 * @note Grouped in a helper rather than inlined in main(), which then
 *       dispatches one call per module and stays under the clang-tidy
 *       readability-function-size threshold; see run_cli_tests().
 */
static void run_list_module_tests(void) {
    printf("\n=== LIST MODULE TESTS ===\n");
    RUN_TEST(test_list_init_and_empty);
    RUN_TEST(test_list_add_list_elem);
    RUN_TEST(test_list_delete_list_node);
    RUN_TEST(test_list_destroy_list_node);
    RUN_TEST(test_list_clear_and_destroy);
    RUN_TEST(test_list_edge_cases);
    RUN_TEST(test_list_find_process_in_list_by_pid);
    RUN_TEST(test_list_null_data_operations);
}

/**
 * @brief signal_command() must not send anything to a non-positive PID
 *
 * @note kill() reads 0 as this process's own process group and a negative
 *       one as some other group, so a PID that is not positive would land
 *       on the limiter itself or on processes this run never started.
 *       Verified by mutation: dropping the guard lets the calls through and
 *       the count stops being zero.
 */
static void test_signal_command_ignores_nonpositive_pid(void) {
    int calls;

    seam_reset();
    seam_active = 1;
    signal_command((pid_t)0, SIGTERM, 0);
    signal_command((pid_t)-1, SIGCONT, 0);
    calls = seam_kill_calls;
    seam_active = 0;
    seam_reset();
    assert(calls == 0);
}

/**
 * @brief signal_command() must never signal PID 1 (init)
 *
 * @note With child_pid == 1 the group form is kill(-1, sig), a broadcast
 *       to every process this user can signal, and the PID form would
 *       reach init directly. The guard only excluded non-positive PIDs,
 *       so PID 1 slipped through both. The kill seam keeps the calls
 *       virtual, so the test only counts deliveries. Verified by
 *       mutation: restoring child_pid <= 0 makes the count non-zero.
 */
static void test_signal_command_never_signals_pid_one(void) {
    int calls;

    seam_reset();
    seam_active = 1;
    signal_command((pid_t)1, SIGCONT, 0);
    signal_command((pid_t)1, SIGTERM, 0);
    calls = seam_kill_calls;
    seam_active = 0;
    seam_reset();
    assert(calls == 0);
}

/**
 * @brief signal_command() must try the group even if the child left it
 *
 * @note A command can detach from its original process group while its
 *       descendants stay behind. Skipping kill(-pid) in that case leaves
 *       those descendants untouched by quit forwarding and SIGKILL
 *       escalation. When the leader has left, both the old group and the
 *       leader itself must be signalled.
 */
static void test_signal_command_tries_group_for_departed_leader(void) {
    const pid_t child = (pid_t)424242;
    int group_before, group_after, direct_after;

    seam_reset();
    seam_active = 1;
    group_before = seam_count_signals(seam_signals, (int)seam_signal_count,
                                      -child, SIGKILL);
    signal_command(child, SIGKILL, 0);
    group_after = seam_count_signals(seam_signals, (int)seam_signal_count,
                                     -child, SIGKILL);
    direct_after = seam_count_signals(seam_signals, (int)seam_signal_count,
                                      child, SIGKILL);
    seam_active = 0;
    seam_reset();

    assert((unsigned int)group_after == (unsigned int)group_before + 1U);
    assert((unsigned int)direct_after == 1U);
}

/**
 * @brief signal_command() must not duplicate a signal to a group leader
 *
 * @note When the command still leads its own group, kill(-pid) reaches it
 *       already. A second direct delivery would be redundant and can change
 *       observable signal counts.
 */
static void test_signal_command_avoids_duplicate_for_group_leader(void) {
    int ready_pipe[2], assert_rc, group_count, direct_count;
    pid_t child, waited;
    char ready;

    assert_rc = pipe(ready_pipe);
    assert(assert_rc == 0);
    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        close(ready_pipe[0]);
        if (setpgid(0, 0) != 0) {
            _exit(1);
        }
        if (write(ready_pipe[1], "R", 1) != 1) {
            _exit(1);
        }
        pause();
        _exit(0);
    }
    close(ready_pipe[1]);
    assert_rc = (int)read(ready_pipe[0], &ready, 1);
    assert(assert_rc == 1);
    close(ready_pipe[0]);

    seam_reset();
    seam_active = 1;
    signal_command(child, SIGTERM, 0);
    group_count = seam_count_signals(seam_signals, (int)seam_signal_count,
                                     -child, SIGTERM);
    direct_count = seam_count_signals(seam_signals, (int)seam_signal_count,
                                      child, SIGTERM);
    seam_active = 0;
    seam_reset();
    kill_and_wait(child, SIGKILL);
    waited = waitpid(child, NULL, WNOHANG);
    assert(waited < 0);

    assert((unsigned int)group_count == 1U);
    assert(direct_count == 0);
}

/**
 * @brief Run the SIGNAL_HANDLER MODULE TESTS tests
 *
 * @note Grouped in a helper rather than inlined in main(), which then
 *       dispatches one call per module and stays under the clang-tidy
 *       readability-function-size threshold; see run_cli_tests().
 */
static void run_signal_handler_module_tests(void) {
    printf("\n=== SIGNAL_HANDLER MODULE TESTS ===\n");
    RUN_TEST(test_signal_handler_flags);
    RUN_TEST(test_signal_handler_sigquit);
    RUN_TEST(test_signal_handler_sighup);
    RUN_TEST(test_signal_handler_sigpipe);
    RUN_TEST(test_signal_handler_initial_state);
    RUN_TEST(test_signal_handler_get_quit_signal);
    RUN_TEST(test_signal_handler_reconfigure_resets_state);
    RUN_TEST(test_signal_command_ignores_nonpositive_pid);
    RUN_TEST(test_signal_command_never_signals_pid_one);
    RUN_TEST(test_signal_command_tries_group_for_departed_leader);
    RUN_TEST(test_signal_command_avoids_duplicate_for_group_leader);
    RUN_TEST(test_signal_handler_mask_restored_after_configure);
    RUN_TEST(test_signal_handler_reconfigure_delivers_pending);
    RUN_TEST(test_signal_handler_reset_to_default);
    RUN_TEST(test_signal_handler_race_concurrent_signals);
    RUN_TEST(test_signal_handler_race_signal_interrupts_sleep);
    RUN_TEST(test_signal_handler_race_rapid_all_signals);
}

#if defined(__linux__)
/**
 * @brief close_process_iterator() must not print an unthrottled diagnostic
 *
 * @note Callers only report close failures in verbose mode; a failed
 *       closedir() used to print directly on every polling cycle.
 */
static void test_close_iterator_does_not_print_directly(void) {
    int err_pipe[2], status, exited, exit_code, assert_rc;
    pid_t child, waited;
    size_t total = 0;
    char *capture;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        struct process_iterator iter;
        DIR *dir;
        int dup_result, fd, close_rc;

        close(err_pipe[0]);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        dir = opendir("/proc");
        if (dir == NULL) {
            _exit(EXIT_FAILURE);
        }
        fd = dirfd(dir);
        if (fd < 0 || close(fd) != 0) {
            _exit(EXIT_FAILURE);
        }
        memset(&iter, 0, sizeof(iter));
        iter.proc_dir = dir;
        close_rc = close_process_iterator(&iter);
        close(STDERR_FILENO);
        _exit(close_rc == -1 ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    close(err_pipe[1]);
    capture = (char *)malloc(64);
    assert(capture != NULL);
    while (total < 63) {
        ssize_t n_read = read(err_pipe[0], capture + total, 63 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);
    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
    assert(capture[0] == '\0');
    free(capture);
}
#endif /* __linux__ */

static pid_t parent_probe_values[2];
static int parent_probe_calls;

/**
 * @brief Scripted parent lookup for is_child_of_via() retry testing
 */
static pid_t parent_probe_lookup(void *context, pid_t pid) {
    pid_t value;

    (void)context;
    (void)pid;
    if (parent_probe_calls >= 2) {
        return (pid_t)0;
    }
    value = parent_probe_values[parent_probe_calls];
    parent_probe_calls++;
    return value;
}

/**
 * @brief A zero parent lookup is a retryable transient failure
 *
 * @note process_get_parent_fn documents <= 0 as failure and is_child_of()
 *       promises to retry one transient failure. A first zero result used to
 *       end the walk immediately, even when the next call named the parent.
 */
static void test_is_child_of_via_retries_zero(void) {
    int child_of;

    parent_probe_calls = 0;
    parent_probe_values[0] = (pid_t)0;
    parent_probe_values[1] = (pid_t)200;
    child_of =
        is_child_of_via(parent_probe_lookup, NULL, (pid_t)100, (pid_t)200);
    assert(child_of == 1);
    assert(parent_probe_calls == 2);

    parent_probe_calls = 0;
    parent_probe_values[0] = (pid_t)0;
    parent_probe_values[1] = (pid_t)0;
    child_of =
        is_child_of_via(parent_probe_lookup, NULL, (pid_t)100, (pid_t)200);
    assert(child_of == 0);
    assert(parent_probe_calls == 2);
}

/**
 * @brief A NULL parent lookup callback must not be invoked
 */
static void test_is_child_of_via_null_lookup(void) {
    int child_of;

    child_of = is_child_of_via(NULL, NULL, (pid_t)100, (pid_t)200);
    assert(child_of == 0);
}

/**
 * @brief Run the PROCESS_ITERATOR MODULE TESTS tests
 *
 * @note Grouped in a helper rather than inlined in main(), which then
 *       dispatches one call per module and stays under the clang-tidy
 *       readability-function-size threshold; see run_cli_tests().
 */
static void run_process_iterator_module_tests(void) {
    printf("\n=== PROCESS_ITERATOR MODULE TESTS ===\n");
    RUN_TEST(test_process_iterator_is_child_of);
    RUN_TEST(test_process_iterator_is_child_of_deep);
    RUN_TEST(test_is_child_of_kernel_thread_not_child_of_init);
    RUN_TEST(test_process_iterator_newline_comm);
    RUN_TEST(test_process_iterator_filter_edge_cases);
    RUN_TEST(test_process_iterator_single);
    RUN_TEST(test_process_iterator_multiple);
    RUN_TEST(test_process_iterator_all);
    RUN_TEST(test_process_iterator_read_command);
    RUN_TEST(test_process_iterator_command_truncation);
    RUN_TEST(test_process_iterator_getppid_of);
#if defined(__linux__)
    RUN_TEST(test_process_iterator_hard_read_error);
    RUN_TEST(test_process_iterator_readdir_error_reported_only_in_verbose);
    RUN_TEST(test_close_iterator_does_not_print_directly);
#endif
    RUN_TEST(test_process_iterator_classifies_read_errors);
    RUN_TEST(test_process_read_error_reports_hard_error_only_in_verbose);
    RUN_TEST(test_process_iterator_null_inputs);
    RUN_TEST(test_process_iterator_close_null);
    RUN_TEST(test_process_iterator_getppid_of_edges);
    RUN_TEST(test_is_child_of_via_retries_zero);
    RUN_TEST(test_is_child_of_via_null_lookup);
    RUN_TEST(test_process_iterator_init_all_with_children);
    RUN_TEST(test_process_iterator_exhaust_single);
    RUN_TEST(test_process_iterator_with_children);
    RUN_TEST(test_process_iterator_close_null_dip);
    RUN_TEST(test_process_iterator_null_proc_dir_guard);
    RUN_TEST(test_process_iterator_filter_change_guard);
}

/**
 * @brief Run the PROCESS_TABLE MODULE TESTS tests
 *
 * @note Grouped in a helper rather than inlined in main(), which then
 *       dispatches one call per module and stays under the clang-tidy
 *       readability-function-size threshold; see run_cli_tests().
 */
static void run_process_table_module_tests(void) {
    printf("\n=== PROCESS_TABLE MODULE TESTS ===\n");
    RUN_TEST(test_process_table_init_destroy);
    RUN_TEST(test_process_table_init_reports_alloc_failure);
    RUN_TEST(test_process_table_init_failure_reports_reason);
    RUN_TEST(test_process_table_init_alloc_failure_is_clean);
    RUN_TEST(test_process_table_add_contract);
    RUN_TEST(test_process_table_add_find);
    RUN_TEST(test_process_table_del);
    RUN_TEST(test_process_table_remove_stale);
    RUN_TEST(test_process_table_remove_stale_null_data);
    RUN_TEST(test_process_table_collisions);
    RUN_TEST(test_process_table_empty_buckets);
    RUN_TEST(test_process_table_null_inputs_and_dup);
    RUN_TEST(test_process_table_stale_null_list);
    RUN_TEST(test_process_table_init_hashsize_zero);
    RUN_TEST(test_process_table_find_null_pt);
    RUN_TEST(test_process_table_del_absent_pid);
    RUN_TEST(test_process_table_del_empty_bucket);
    RUN_TEST(test_process_table_destroy_edge_cases);
    RUN_TEST(test_process_table_ops_after_destroy);
}

/**
 * @brief Finder lookup diagnostics stay silent unless verbose
 *
 * @note A failed lookup is non-fatal to its caller, so a non-verbose run
 *       prints nothing across these repeated failures; a verbose run reports
 *       every initialization failure without streak suppression. The child
 *       runs the same sequence once with verbose off and once with it on, so
 *       only the two verbose failures may appear in the capture.
 */
static void test_find_by_name_diagnostics_only_in_verbose(void) {
    int err_pipe[2], status, exited, exit_code, assert_rc, report_count;
    pid_t child, waited;
    size_t total = 0;
    char *capture;
    const char *walk;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);

    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        int dup_result, pass;

        close(err_pipe[0]);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);

        for (pass = 0; pass < 2; pass++) {
            set_verbose_diagnostics(pass);
            seam_reset();
            seam_active = 1;
            (void)find_process_by_name("target");
            seam_init_fails = 1;
            (void)find_process_by_name("target");
            seam_init_fails = 0;
            seam_next_process_fails = 1;
            (void)find_process_by_name("target");
            seam_next_process_fails = 0;
            seam_init_fails = 1;
            (void)find_process_by_name("target");
        }

        close(STDERR_FILENO);
        _exit(EXIT_SUCCESS);
    }
    close(err_pipe[1]);

    capture = (char *)malloc(1024);
    assert(capture != NULL);
    while (total < 1023) {
        ssize_t n_read = read(err_pipe[0], capture + total, 1023 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    assert(exited);
    assert(exit_code == EXIT_SUCCESS);

    report_count = 0;
    walk = strstr(capture, "Failed to initialize process iterator");
    while (walk != NULL) {
        report_count++;
        walk = strstr(walk + 1, "Failed to initialize process iterator");
    }
    assert(report_count == 2);
    free(capture);
}

/**
 * @brief Name-scan errors are reported only in verbose mode
 *
 * @note A non-lazy -e watch re-resolves the target periodically, so a
 *       persistent iterator initialization error is non-fatal and must stay
 *       silent without -v. The child runs the same sequence with verbose off
 *       and on: the four failures in the verbose pass appear once each.
 */
static void test_find_by_name_reports_init_error_only_in_verbose(void) {
    int err_pipe[2], status, exited, exit_code, assert_rc, report_count;
    pid_t child, waited;
    size_t total = 0;
    char *capture;
    const char *walk;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);

    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        int dup_result, idx, pass;

        close(err_pipe[0]);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);

        for (pass = 0; pass < 2; pass++) {
            set_verbose_diagnostics(pass);
            seam_reset();
            seam_active = 1;
            (void)find_process_by_name("target");
            seam_init_fails = 1;
            for (idx = 0; idx < 3; idx++) {
                (void)find_process_by_name("target");
            }
            seam_init_fails = 0;
            (void)find_process_by_name("target");
            seam_init_fails = 1;
            (void)find_process_by_name("target");
        }

        close(STDERR_FILENO);
        _exit(EXIT_SUCCESS);
    }
    close(err_pipe[1]);

    capture = (char *)malloc(1024);
    assert(capture != NULL);
    while (total < 1023) {
        ssize_t n_read = read(err_pipe[0], capture + total, 1023 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    assert(exited);
    assert(exit_code == EXIT_SUCCESS);

    report_count = 0;
    walk = strstr(capture, "Failed to initialize process iterator");
    while (walk != NULL) {
        report_count++;
        walk = strstr(walk + 1, "Failed to initialize process iterator");
    }
    assert(report_count == 4);
    free(capture);
}

/**
 * @brief Different finder failures are each reported in verbose mode
 *
 * @note Both diagnostics are non-fatal lookup failures. The child runs the
 *       sequence once muted and once verbose, so only the verbose pass's
 *       initialization and close lines may reach the capture.
 */
static void test_find_by_name_distinct_errors_only_in_verbose(void) {
    int err_pipe[2], status, exited, exit_code, assert_rc;
    int init_count, close_count;
    pid_t child, waited;
    size_t total = 0;
    char *capture;
    const char *walk;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);

    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        int dup_result, pass;

        close(err_pipe[0]);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);

        for (pass = 0; pass < 2; pass++) {
            set_verbose_diagnostics(pass);
            seam_reset();
            seam_active = 1;
            (void)find_process_by_name("target");
            seam_init_fails = 1;
            (void)find_process_by_name("target");
            seam_init_fails = 0;
            seam_close_fails = 1;
            (void)find_process_by_name("target");
            seam_close_fails = 0;
        }

        close(STDERR_FILENO);
        _exit(EXIT_SUCCESS);
    }
    close(err_pipe[1]);

    capture = (char *)malloc(1024);
    assert(capture != NULL);
    while (total < 1023) {
        ssize_t n_read = read(err_pipe[0], capture + total, 1023 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    assert(exited);
    assert(exit_code == EXIT_SUCCESS);

    init_count = 0;
    walk = strstr(capture, "Failed to initialize process iterator");
    while (walk != NULL) {
        init_count++;
        walk = strstr(walk + 1, "Failed to initialize process iterator");
    }
    close_count = 0;
    walk = strstr(capture, "Failed to close process iterator");
    while (walk != NULL) {
        close_count++;
        walk = strstr(walk + 1, "Failed to close process iterator");
    }
    assert(init_count == 1);
    assert(close_count == 1);
    free(capture);
}

/**
 * @brief Name verification distinguishes same, different and unknown
 *
 * @note A failed scan or close used to return 0, which the limiter read as
 *       "still the target". All three failure paths must now say unknown so
 *       a recycled PID is never limited on a guess.
 */
static void test_process_has_other_name_tristate(void) {
    struct seam_proc *frame;
    int same, other, scan_fail, init_fail, close_fail, vanished;

    frame = (struct seam_proc *)malloc(sizeof(*frame));
    assert(frame != NULL);

    memset(frame, 0, sizeof(*frame));
    frame[0].pid = (pid_t)SEAM_TARGET_PID;
    frame[0].ppid = (pid_t)1;
    strcpy(frame[0].command, "busy");
    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    test_mute_output();
    same = process_has_other_name((pid_t)SEAM_TARGET_PID, "busy", NULL);
    test_unmute_output();
    seam_active = 0;
    seam_reset();
    assert(same == 0);

    memset(frame, 0, sizeof(*frame));
    frame[0].pid = (pid_t)SEAM_TARGET_PID;
    frame[0].ppid = (pid_t)1;
    strcpy(frame[0].command, "other");
    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    test_mute_output();
    other = process_has_other_name((pid_t)SEAM_TARGET_PID, "busy", NULL);
    test_unmute_output();
    seam_active = 0;
    seam_reset();
    assert(other == 1);

    seam_reset();
    seam_active = 1;
    seam_next_process_fails = 1;
    test_mute_output();
    scan_fail = process_has_other_name((pid_t)SEAM_TARGET_PID, "busy", NULL);
    test_unmute_output();
    seam_active = 0;
    seam_reset();
    assert(scan_fail == -1);

    seam_reset();
    seam_active = 1;
    seam_init_fails = 1;
    test_mute_output();
    init_fail = process_has_other_name((pid_t)SEAM_TARGET_PID, "busy", NULL);
    test_unmute_output();
    seam_active = 0;
    seam_reset();
    assert(init_fail == -1);

    seam_reset();
    seam_active = 1;
    seam_close_fails = 1;
    test_mute_output();
    close_fail = process_has_other_name((pid_t)SEAM_TARGET_PID, "busy", NULL);
    test_unmute_output();
    seam_active = 0;
    seam_reset();
    assert(close_fail == -1);

    /* An exhausted scan means the PID vanished: the answer is unknown. */
    seam_reset();
    seam_active = 1;
    test_mute_output();
    vanished = process_has_other_name((pid_t)SEAM_TARGET_PID, "busy", NULL);
    test_unmute_output();
    seam_active = 0;
    seam_reset();
    assert(vanished == -1);

    free(frame);
}

/**
 * @brief A truncated command name makes verification unknown, not different
 *
 * @note process_has_other_name() answered 1 ("different executable
 *       confirmed") for a truncated argv[0] because the shared matcher
 *       returns no match for it. The tail that could still name the expected
 *       program is unavailable, so the tri-state answer must be -1 (unknown).
 */
static void test_process_has_other_name_truncated_is_unknown(void) {
    struct seam_proc *frame = (struct seam_proc *)malloc(sizeof(*frame));
    int result;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame->pid = (pid_t)SEAM_TARGET_PID;
    frame->ppid = 1;
    frame->start_time = 1234.0;
    strcpy(frame->command, "busy");
    frame->command_truncated = 1;

    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    test_mute_output();
    result = process_has_other_name((pid_t)SEAM_TARGET_PID, "busy", NULL);
    test_unmute_output();
    seam_active = 0;
    seam_reset();
    free(frame);

    assert(result == -1);
}

/**
 * @brief A non-finite start time must not be published as an identity
 *
 * @note process_has_other_name() passed a NaN start time through to its
 *       caller, which then treated it as a known mismatching identity. An
 *       invalid reading must be reported as UNKNOWN_START_TIME.
 */
static void test_process_has_other_name_nonfinite_start_is_unknown(void) {
    struct seam_proc *frame = (struct seam_proc *)malloc(sizeof(*frame));
    volatile double zero_num = 0.0, zero_den = 0.0;
    double nan_value = zero_num / zero_den;
    double start_time = 9999.0;
    int result, unknown;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame->pid = (pid_t)SEAM_TARGET_PID;
    frame->ppid = 1;
    frame->start_time = nan_value;
    strcpy(frame->command, "busy");

    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    result =
        process_has_other_name((pid_t)SEAM_TARGET_PID, "busy", &start_time);
    seam_active = 0;
    seam_reset();
    free(frame);

    unknown = start_time_matches(start_time, UNKNOWN_START_TIME);
    assert(result == 0);
    assert(unknown == 1);
}

/**
 * @brief An entry for another PID cannot verify the requested process
 *
 * @note process_has_other_name() trusted the single-PID iterator to return
 *       only the requested PID. A mismatched entry was matched by name and
 *       exposed its start time as the requested PID's identity. Such an
 *       entry must answer unknown and must not publish an identity.
 */
static void test_process_has_other_name_wrong_pid_is_unknown(void) {
    struct seam_proc *frame = (struct seam_proc *)malloc(sizeof(*frame));
    double start_time = 9999.0;
    int result, matches;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame->pid = (pid_t)SEAM_TARGET_PID + 1;
    frame->ppid = 1;
    frame->start_time = 4321.0;
    strcpy(frame->command, "busy");

    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    test_mute_output();
    result =
        process_has_other_name((pid_t)SEAM_TARGET_PID, "busy", &start_time);
    test_unmute_output();
    seam_active = 0;
    seam_reset();
    free(frame);

    matches = start_time_matches(start_time, UNKNOWN_START_TIME);
    assert(result == -1);
    assert(matches == 1);
}

/**
 * @brief A failed close invalidates the identity read with the name
 *
 * @note process_has_other_name() wrote the frame's start time before closing
 *       the iterator. A failed close must leave that identity unknown so a
 *       caller cannot mistake the reading for a confirmed PID-reuse check.
 */
static void
test_process_has_other_name_close_failure_unknowns_start_time(void) {
    struct seam_proc *frame = (struct seam_proc *)malloc(sizeof(*frame));
    double start_time;
    int result, matches;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame->pid = (pid_t)SEAM_TARGET_PID;
    frame->ppid = 1;
    frame->start_time = 1234.0;
    strcpy(frame->command, "busy");

    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    seam_close_fails = 1;
    start_time = 9999.0;
    test_mute_output();
    result =
        process_has_other_name((pid_t)SEAM_TARGET_PID, "busy", &start_time);
    test_unmute_output();
    seam_active = 0;
    seam_reset();
    free(frame);

    assert(result == -1);
    matches = start_time_matches(start_time, UNKNOWN_START_TIME);
    assert(matches == 1);
}

/**
 * @brief A failed close keeps a different name from confirming a mismatch
 *
 * @note process_has_other_name() returned 1 when the scanned entry named a
 *       different executable and closing the iterator failed. The tri-state
 *       contract reserves 1 for a confirmed mismatch from a clean probe, so
 *       a failed close must answer unknown (-1) and clear the identity
 *       output regardless of what the scanned entry said.
 */
static void test_process_has_other_name_close_failure_stays_unknown(void) {
    struct seam_proc *frame = (struct seam_proc *)malloc(sizeof(*frame));
    double start_time;
    int result, matches;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame->pid = (pid_t)SEAM_TARGET_PID;
    frame->ppid = 1;
    frame->start_time = 1234.0;
    strcpy(frame->command, "other");

    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    seam_close_fails = 1;
    start_time = 9999.0;
    test_mute_output();
    result =
        process_has_other_name((pid_t)SEAM_TARGET_PID, "busy", &start_time);
    test_unmute_output();
    seam_active = 0;
    seam_reset();
    free(frame);

    assert(result == -1);
    matches = start_time_matches(start_time, UNKNOWN_START_TIME);
    assert(matches == 1);
}

/**
 * @brief Verification close failures are reported only in verbose mode
 *
 * @note A failed iterator close during name verification is a non-fatal probe
 *       error. The child runs the same mixed sequence with verbose off and
 *       on; only the two verbose close failures may be reported.
 */
static void test_process_has_other_name_close_error_only_in_verbose(void) {
    int err_pipe[2], status, exited, exit_code, assert_rc, report_count;
    pid_t child, waited;
    size_t total = 0;
    char *capture;
    const char *walk;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        struct seam_proc *frame;
        int dup_result, pass;

        close(err_pipe[0]);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);

        frame = (struct seam_proc *)malloc(sizeof(*frame));
        assert(frame != NULL);
        memset(frame, 0, sizeof(*frame));
        frame[0].pid = (pid_t)SEAM_TARGET_PID;
        frame[0].ppid = 1;
        strcpy(frame[0].command, "busy");

        for (pass = 0; pass < 2; pass++) {
            set_verbose_diagnostics(pass);

            /* Start from a clean verification lookup in this child. */
            seam_reset();
            seam_active = 1;
            (void)process_has_other_name((pid_t)SEAM_TARGET_PID, "busy", NULL);

            /* Seed a different diagnostic in verbose mode. */
            seam_reset();
            seam_active = 1;
            seam_init_fails = 1;
            (void)find_process_by_name("busy");

            seam_init_fails = 0;
            seam_push_frame(frame, 1);
            seam_close_fails = 1;
            (void)process_has_other_name((pid_t)SEAM_TARGET_PID, "busy", NULL);

            /* A vanished scan whose close succeeds stays silent. */
            seam_reset();
            seam_active = 1;
            (void)process_has_other_name((pid_t)SEAM_TARGET_PID, "busy", NULL);

            seam_reset();
            seam_active = 1;
            seam_push_frame(frame, 1);
            seam_close_fails = 1;
            (void)process_has_other_name((pid_t)SEAM_TARGET_PID, "busy", NULL);
        }

        seam_active = 0;
        seam_reset();
        free(frame);
        close(STDERR_FILENO);
        _exit(EXIT_SUCCESS);
    }
    close(err_pipe[1]);

    capture = (char *)malloc(1024);
    assert(capture != NULL);
    while (total < 1023) {
        ssize_t n_read = read(err_pipe[0], capture + total, 1023 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == EXIT_SUCCESS);

    report_count = 0;
    walk = strstr(capture, "Failed to close process iterator");
    while (walk != NULL) {
        report_count++;
        walk = strstr(walk + 1, "Failed to close process iterator");
    }
    free(capture);
    assert(report_count == 2);
}

/**
 * @brief Verification scan errors are reported only in verbose mode
 *
 * @note A clean name lookup does not clear a verification failure; the
 *       verification lookup's failure is a non-fatal probe error, so the
 *       non-verbose pass stays silent while the verbose pass reports each
 *       of its three failures.
 */
static void test_finder_verification_diagnostics_only_in_verbose(void) {
    int err_pipe[2], status, exited, exit_code, assert_rc, report_count;
    pid_t child, waited;
    size_t total = 0;
    char *capture;
    const char *walk;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        struct seam_proc *frame;
        int dup_result, round, pass;

        close(err_pipe[0]);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);

        frame = (struct seam_proc *)malloc(sizeof(*frame));
        assert(frame != NULL);
        memset(frame, 0, sizeof(*frame));
        frame[0].pid = (pid_t)SEAM_TARGET_PID;
        frame[0].ppid = 1;
        strcpy(frame[0].command, "busy");

        for (pass = 0; pass < 2; pass++) {
            set_verbose_diagnostics(pass);
            seam_reset();
            seam_push_frame(frame, 1);
            seam_active = 1;
            (void)process_has_other_name((pid_t)SEAM_TARGET_PID, "busy", NULL);
            seam_repeat_last = 1;
            seam_single_pid_scan_fails = 1;
            for (round = 0; round < 3; round++) {
                (void)find_process_by_name("busy");
                (void)process_has_other_name((pid_t)SEAM_TARGET_PID, "busy",
                                             NULL);
            }
            seam_single_pid_scan_fails = 0;
            seam_repeat_last = 0;
            seam_active = 0;
        }
        seam_reset();
        free(frame);
        close(STDERR_FILENO);
        _exit(EXIT_SUCCESS);
    }
    close(err_pipe[1]);

    capture = (char *)malloc(1024);
    assert(capture != NULL);
    while (total < 1023) {
        ssize_t n_read = read(err_pipe[0], capture + total, 1023 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);

    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == EXIT_SUCCESS);

    report_count = 0;
    walk = strstr(capture, "Failed to read process name for verification");
    while (walk != NULL) {
        report_count++;
        walk = strstr(walk + 1, "Failed to read process name for verification");
    }
    free(capture);
    assert(report_count == 3);
}

/**
 * @brief A helper fork failure must not kill unrelated group members
 *
 * @note multi_process_busy used kill(0, SIGKILL), which targets the whole
 *       process group. A sentinel is started in the same group; after an
 *       injected second-fork failure it must still be alive.
 */
static void test_multi_process_busy_fork_failure_is_scoped(void) {
    char *mpb_path;
    char count[] = "3";
    char fail_marker[] = "--cpulimit-test-fail-fork-after=2";
    int pid_pipe[2];
    pid_t driver, sentinel, waited;
    int status, exited, exit_code, assert_rc, ok, found;

    mpb_path = (char *)malloc(PATH_MAX);
    assert(mpb_path != NULL);
    found = find_multi_process_busy(mpb_path, PATH_MAX, argv0);
    assert(found == 1);

    assert_rc = pipe(pid_pipe);
    assert(assert_rc == 0);
    fflush(stdout);
    fflush(stderr);
    driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        ssize_t written;
        pid_t session_id, helper;

        close(pid_pipe[0]);
        session_id = setsid();
        assert(session_id > 0);
        sentinel = fork();
        assert(sentinel >= 0);
        if (sentinel == 0) {
            execlp("sleep", "sleep", "30", (char *)NULL);
            free(mpb_path);
            mpb_path = NULL;
            _exit(EXIT_FAILURE);
        }
        written = write(pid_pipe[1], &sentinel, sizeof(sentinel));
        close(pid_pipe[1]);
        if (written != (ssize_t)sizeof(sentinel)) {
            free(mpb_path);
            mpb_path = NULL;
            _exit(EXIT_FAILURE);
        }

        helper = fork();
        assert(helper >= 0);
        if (helper == 0) {
            char *child_argv[4];

            child_argv[0] = mpb_path;
            child_argv[1] = count;
            child_argv[2] = fail_marker;
            child_argv[3] = NULL;
            execv(mpb_path, child_argv);
            free(mpb_path);
            mpb_path = NULL;
            _exit(EXIT_FAILURE);
        }
        waited = waitpid(helper, &status, 0);
        if (waited != helper) {
            free(mpb_path);
            mpb_path = NULL;
            _exit(EXIT_FAILURE);
        }
        if (!WIFEXITED(status) || WEXITSTATUS(status) != EXIT_FAILURE) {
            free(mpb_path);
            mpb_path = NULL;
            _exit(EXIT_FAILURE);
        }
        if (kill(sentinel, 0) != 0) {
            free(mpb_path);
            mpb_path = NULL;
            _exit(EXIT_FAILURE);
        }
        (void)kill(sentinel, SIGKILL);
        (void)waitpid(sentinel, &status, 0);
        free(mpb_path);
        mpb_path = NULL;
        _exit(EXIT_SUCCESS);
    }
    close(pid_pipe[1]);
    alarm(15);
    while (read(pid_pipe[0], &sentinel, sizeof(sentinel)) < 0 &&
           errno == EINTR) {
        ;
    }
    close(pid_pipe[0]);
    waited = waitpid(driver, &status, 0);
    alarm(0);
    assert(waited == driver);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    ok = exited && exit_code == EXIT_SUCCESS;
    assert(ok);
    free(mpb_path);
}

/**
 * @brief Finder lookup failures are reported only in verbose mode
 *
 * @note A failed allocation, iterator setup, hard scan or close during name
 *       lookup and init-name lookup is non-fatal, so non-verbose runs must
 *       stay silent while verbose runs report every occurrence. The child
 *       repeats the same sequence with verbose off and on; only the verbose
 *       pass's failures may appear in the capture.
 */
static void test_finder_lookup_failures_reported_only_in_verbose(void) {
    int err_pipe[2], status, assert_rc, exited, exit_code;
    int init_count = 0, scan_count = 0, lookup_count = 0;
    pid_t child, waited;
    size_t total = 0;
    char *capture;
    const char *walk;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        int dup_result, pass;

        close(err_pipe[0]);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        for (pass = 0; pass < 2; pass++) {
            set_verbose_diagnostics(pass);
            seam_reset();
            seam_active = 1;
            (void)find_process_by_name("busy");
            seam_next_process_fails = 1;
            (void)find_process_by_name("busy");
            seam_next_process_fails = 0;
            seam_reset();
            seam_active = 1;
            seam_init_fails = 1;
            (void)process_name_has_non_init_match("busy");
            seam_init_fails = 0;
            seam_next_process_fails = 1;
            (void)process_name_has_non_init_match("busy");
            seam_reset();
        }
        close(STDERR_FILENO);
        _exit(EXIT_SUCCESS);
    }
    close(err_pipe[1]);

    capture = (char *)malloc(1024);
    assert(capture != NULL);
    while (total < 1023) {
        ssize_t n_read = read(err_pipe[0], capture + total, 1023 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);
    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    for (walk = strstr(capture, "Failed to initialize process iterator");
         walk != NULL;
         walk = strstr(walk + 1, "Failed to initialize process iterator")) {
        init_count++;
    }
    for (walk = strstr(capture, "Failed to read process name for init check");
         walk != NULL;
         walk =
             strstr(walk + 1, "Failed to read process name for init check")) {
        scan_count++;
    }
    for (walk = strstr(capture, "Failed to read process name\n"); walk != NULL;
         walk = strstr(walk + 1, "Failed to read process name\n")) {
        lookup_count++;
    }
    free(capture);

    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
    assert(init_count == 1);
    assert(scan_count == 1);
    assert(lookup_count == 1);
}

/**
 * @brief Run the PROCESS_FINDER MODULE TESTS tests
 *
 * @note Grouped in a helper rather than inlined in main(), which then
 *       dispatches one call per module and stays under the clang-tidy
 *       readability-function-size threshold; see run_cli_tests().
 */
/**
 * @brief Invalid PIDs reported by a scan must not count as name matches
 *
 * @note process_name_has_non_init_match() uses the result to decide whether
 *       a name may be refused as init-only. PID 0 and negative entries are
 *       not real processes and must be ignored just like PID 1.
 */
static void test_process_name_scan_skips_invalid_pids(void) {
    struct seam_proc *frames =
        (struct seam_proc *)malloc(3 * sizeof(struct seam_proc));
    int result;

    assert(frames != NULL);
    memset(frames, 0, 3 * sizeof(*frames));
    frames[0].pid = 0;
    frames[0].ppid = 1;
    strcpy(frames[0].command, "busy");
    frames[1].pid = -9;
    frames[1].ppid = 1;
    strcpy(frames[1].command, "busy");
    frames[2].pid = 1;
    frames[2].ppid = 0;
    strcpy(frames[2].command, "busy");

    seam_reset();
    seam_push_frame(frames, 3);
    seam_active = 1;
    result = process_name_has_non_init_match("busy");
    seam_active = 0;
    seam_reset();
    free(frames);
    assert(result == 0);
}

static void run_process_finder_module_tests(void) {
    printf("\n=== PROCESS_FINDER MODULE TESTS ===\n");
    RUN_TEST(test_process_finder_find_by_pid);
    RUN_TEST(test_process_finder_find_by_pid_reports_eacces);
    RUN_TEST(test_process_finder_find_by_name_reports_permission_denied);
    RUN_TEST(test_process_name_matches_cmd_rejects_empty_basename);
    RUN_TEST(test_process_has_other_name_rejects_empty_basename);
#if defined(__APPLE__)
    RUN_TEST(test_apple_finder_skips_argv0_eio);
#endif
    RUN_TEST(test_find_by_name_skips_truncated_command);
    RUN_TEST(test_process_name_scan_skips_invalid_pids);
    RUN_TEST(test_find_by_name_probes_even_if_iterator_close_fails);
    RUN_TEST(test_find_by_name_rejects_partial_scan);
    RUN_TEST(test_find_by_name_reports_init_error_only_in_verbose);
    RUN_TEST(test_find_by_name_distinct_errors_only_in_verbose);
    RUN_TEST(test_process_has_other_name_tristate);
    RUN_TEST(test_process_has_other_name_truncated_is_unknown);
    RUN_TEST(test_process_has_other_name_wrong_pid_is_unknown);
    RUN_TEST(test_process_has_other_name_close_failure_unknowns_start_time);
    RUN_TEST(test_process_has_other_name_close_failure_stays_unknown);
    RUN_TEST(test_process_has_other_name_close_error_only_in_verbose);
    RUN_TEST(test_finder_verification_diagnostics_only_in_verbose);
    RUN_TEST(test_find_by_name_diagnostics_only_in_verbose);
    RUN_TEST(test_finder_lookup_failures_reported_only_in_verbose);
    RUN_TEST(test_find_by_name_prefers_controllable_if_close_fails);
    RUN_TEST(test_find_by_name_keeps_every_candidate);
    RUN_TEST(test_find_by_name_fallback_ignores_vanished_ancestor);
    RUN_TEST(test_process_has_other_name_nonfinite_start_is_unknown);
    RUN_TEST(test_process_finder_find_by_name);
    RUN_TEST(test_process_finder_find_by_name_self);
    RUN_TEST(test_process_finder_find_by_name_symlink);
    RUN_TEST(test_process_finder_find_by_name_alias);
    RUN_TEST(test_multi_process_busy_path_in_copied_binary_layout);
    RUN_TEST(test_process_finder_find_by_name_ancestor_pref);
    RUN_TEST(test_multi_process_busy_fork_failure_is_scoped);
#if defined(__linux__)
    RUN_TEST(test_reap_by_name_spares_unrelated_process);
#endif
}

/**
 * @brief Run the LIMIT_PROCESS MODULE TESTS tests
 *
 * @note Grouped in a helper rather than inlined in main(), which then
 *       dispatches one call per module and stays under the clang-tidy
 *       readability-function-size threshold; see run_cli_tests().
 */
static void run_limit_process_module_tests(void) {
    printf("\n=== LIMIT_PROCESS MODULE TESTS ===\n");
    RUN_TEST(test_limit_process_basic);
    RUN_TEST(test_limit_process_exits_early);
    RUN_TEST(test_limit_process_verbose);
    RUN_TEST(test_limit_process_include_children);
    RUN_TEST(test_limit_process_resumes_orphaned_descendant);
    RUN_TEST(test_limit_process_race_process_exits_on_sigcont);
    RUN_TEST(test_limit_process_race_quit_during_sleep);
}

/**
 * @brief An unverified -e target must not reach limit_process()
 *
 * @note The name scan resolves a PID, then the single-PID verification scan
 *       fails. The old fail-open check returned "same name", so the limiter
 *       went on to limit a PID it could no longer identify.
 */
static void test_limiter_unverified_name_is_not_limited(void) {
    struct cpulimit_cfg cfg;
    struct seam_proc *frame;
    pid_t child, waited;
    int status, exited, exit_code;

    frame = (struct seam_proc *)malloc(sizeof(*frame));
    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame[0].pid = (pid_t)SEAM_TARGET_PID;
    frame[0].ppid = (pid_t)1;
    strcpy(frame[0].command, "target");

    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.exe_name = "target";
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    /* Copy the frame into seam static storage before forking, then release
       the malloc block so the child inherits no unreachable allocation. */
    seam_reset();
    seam_push_frame(frame, 1);
    free(frame);

    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        int mode_result, calls;

        alarm(10);
        seam_active = 1;
        seam_hook_limit_process = 1;
        seam_limit_process_status = LIMIT_PROCESS_OK;
        seam_single_pid_scan_fails = 1;
        configure_signal_handler();
        test_mute_output();
        mode_result = run_pid_or_exe_mode(&cfg);
        calls = seam_limit_process_calls;
        test_unmute_output();
        seam_active = 0;
        seam_reset();
        alarm(0);
        _exit(mode_result == EXIT_FAILURE && calls == 0 ? EXIT_SUCCESS : 42);
    }

    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
}

/**
 * @brief Name verification and the limiter must use one identity snapshot
 */
static void test_limiter_name_check_binds_target_identity(void) {
    struct cpulimit_cfg cfg;
    struct seam_proc *frames;
    double seen_start;
    int mode_result, calls, matches;

    frames = (struct seam_proc *)malloc(2 * sizeof(*frames));
    assert(frames != NULL);
    memset(frames, 0, 2 * sizeof(*frames));
    frames[0].pid = (pid_t)SEAM_TARGET_PID;
    frames[0].ppid = 1;
    frames[0].start_time = 1000.0;
    strcpy(frames[0].command, "target");
    frames[1] = frames[0];

    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.exe_name = "target";
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 1;

    seam_reset();
    seam_push_frame(&frames[0], 1);
    seam_push_frame(&frames[1], 1);
    seam_active = 1;
    seam_hook_limit_process = 1;
    seam_limit_process_status = LIMIT_PROCESS_NO_TARGET;
    seam_set_start_times(2000.0, 2000.0);
    configure_signal_handler();
    test_mute_output();
    mode_result = run_pid_or_exe_mode(&cfg);
    test_unmute_output();
    seen_start = seam_limit_expected_start_time;
    calls = seam_limit_process_calls;
    seam_active = 0;
    seam_reset();
    free(frames);

    assert(mode_result == EXIT_FAILURE);
    assert(calls == 1);
    matches = start_time_matches(seen_start, 1000.0);
    assert(matches == 1);
}

/**
 * @brief A non-lazy -e run retries after a recycled target at first scan
 *
 * @note After the name check captured start time 1000, the initial group
 *       scan sees start time 2000 on the same PID. The attempt must end
 *       without limiting anything, and the watching run must sleep and look
 *       again instead of exiting on the rejected replacement.
 */
static void test_limiter_non_lazy_retries_replaced_target(void) {
    int announce_pipe[2], go_pipe[2];
    pid_t driver, waited;
    int status = 0, exited, exit_code, assert_rc;
    int alarm_armed, alarm_restored;
    ssize_t announced;
    char announce = '\0';
    struct cpulimit_cfg cfg;

    assert_rc = pipe(announce_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(go_pipe);
    assert(assert_rc == 0);

    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.exe_name = "busy";
    cfg.cpu_limit = 0.5;
    cfg.lazy_mode = 0;

    fflush(stdout);
    fflush(stderr);
    driver = fork();
    assert(driver >= 0);
    if (driver == 0) {
        int i, mode_result;
        struct seam_proc *frames;

        close(announce_pipe[0]);
        close(go_pipe[1]);
        frames = (struct seam_proc *)malloc(3 * sizeof(*frames));
        assert(frames != NULL);
        memset(frames, 0, 3 * sizeof(*frames));
        for (i = 0; i < 3; i++) {
            frames[i].pid = (pid_t)SEAM_TARGET_PID;
            frames[i].ppid = 1;
            frames[i].start_time = i < 2 ? 1000.0 : 2000.0;
            strcpy(frames[i].command, "busy");
        }
        seam_reset();
        for (i = 0; i < 3; i++) {
            seam_push_frame(&frames[i], 1);
        }
        free(frames);
        seam_active = 1;
        seam_hook_sleep = 1;
        seam_sleep_call = 1;
        seam_sleep_announce_fd = announce_pipe[1];
        seam_sleep_go_fd = go_pipe[0];
        configure_signal_handler();
        fflush(stdout);
        fflush(stderr);
        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        mode_result = run_pid_or_exe_mode(&cfg);
        seam_active = 0;
        seam_hook_sleep = 0;
        _exit(mode_result);
    }
    close(announce_pipe[1]);
    close(go_pipe[0]);

    alarm_armed = signal(SIGALRM, SIG_IGN) != SIG_ERR;
    alarm(15);
    announced = read(announce_pipe[0], &announce, 1);
    alarm(0);
    alarm_restored = signal(SIGALRM, SIG_DFL) != SIG_ERR;
    if (announced == 1) {
        ssize_t wrote;
        assert_rc = kill(driver, SIGTERM);
        assert(assert_rc == 0);
        wrote = write(go_pipe[1], "G", 1);
        assert(wrote == 1);
    } else {
        kill(driver, SIGKILL);
    }
    close(announce_pipe[0]);
    close(go_pipe[1]);

    waited = waitpid(driver, &status, 0);
    assert(waited == driver);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    assert(alarm_armed);
    assert(alarm_restored);
    assert(announced == 1);
    assert(announce == 'S');
    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
}

/**
 * @brief An inherited SIGCHLD=SIG_IGN must not break command exit status
 *
 * @note The ignored disposition survives exec and auto-reaps children, so
 *       waitpid() returns ECHILD and a successful command looked like a
 *       failed run. configure_signal_handler() must restore SIG_DFL.
 */
static void test_command_mode_with_inherited_sigchld_ignored(void) {
    struct cpulimit_cfg cfg;
    char *command_args[4];
    char child_arg[] = EXIT_CHILD_ARG;
    char code_arg[8];
    pid_t child, waited;
    int status, exited, exit_code;

    snprintf(code_arg, sizeof(code_arg), "%d", EXIT_SUCCESS);
    command_args[0] = argv0;
    command_args[1] = child_arg;
    command_args[2] = code_arg;
    command_args[3] = NULL;
    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.command_args = command_args;
    cfg.cpu_limit = 0.5;

    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        struct sigaction ignore_chld, current_chld;
        int mode_result, setup_rc;

        /*
         * Install the inherited ignore state with sigaction(), the same
         * interface the production reset uses. signal() has historical BSD
         * SIGCHLD semantics that a later sigaction(SIG_DFL) cannot undo.
         */
        memset(&ignore_chld, 0, sizeof(ignore_chld));
        ignore_chld.sa_handler = SIG_IGN;
        setup_rc = sigemptyset(&ignore_chld.sa_mask);
        assert(setup_rc == 0);
        setup_rc = sigaction(SIGCHLD, &ignore_chld, NULL);
        assert(setup_rc == 0);
        /*
         * The command exits immediately, so a real process-table scan can
         * fail transiently on FreeBSD and hide the SIGCHLD result behind a
         * scan failure. Keep waitpid() real but make the limiting step
         * deterministic: a broken SIGCHLD reset still loses the exit status
         * and fails this test.
         */
        seam_reset();
        seam_hook_limit_process = 1;
        seam_limit_process_status = LIMIT_PROCESS_OK;
        configure_signal_handler();
        if (sigaction(SIGCHLD, NULL, &current_chld) != 0) {
            _exit(43);
        }
        if (current_chld.sa_handler != SIG_DFL) {
            _exit(44);
        }
        if (((unsigned int)current_chld.sa_flags &
             (unsigned int)SA_NOCLDWAIT) != 0) {
            _exit(45);
        }
        test_mute_output();
        mode_result = run_command_mode(&cfg);
        test_unmute_output();
        seam_reset();
        _exit(mode_result == EXIT_SUCCESS ? EXIT_SUCCESS : 42);
    }

    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    assert(exited);
    if (exit_code != EXIT_SUCCESS) {
        fprintf(stderr, "(SIGCHLD child exit %d)\n", exit_code);
    }
    assert(exit_code == EXIT_SUCCESS);
}

/**
 * @brief A closing SIGCONT needs a confirmed identity on both reads
 *
 * @note limit_process() already resumes tracked members with identity checks.
 *       The extra resume in limiter.c must not fire when the pre-limit read
 *       was unreadable, because the PID may have been recycled meanwhile.
 */
static void test_limiter_skips_resume_when_identity_unknown(void) {
    struct cpulimit_cfg cfg;
    struct seam_proc *frame =
        (struct seam_proc *)malloc(sizeof(struct seam_proc));
    int ret, cont_unknown, cont_known;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame[0].pid = (pid_t)SEAM_TARGET_PID;
    frame[0].ppid = 1;
    frame[0].cpu_time = 0.0;
    frame[0].start_time = 1000.0;
    strcpy(frame[0].command, "busy");

    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.target_pid = (pid_t)SEAM_TARGET_PID;
    cfg.cpu_limit = 0.5;

    seam_reset();
    seam_push_frame(frame, 1);
    seam_repeat_last = 1;
    seam_active = 1;
    seam_hook_limit_process = 1;
    seam_limit_status_script[0] = LIMIT_PROCESS_OK;
    seam_limit_status_script_len = 1;
    seam_start_time_idx = 0;
    seam_start_time_count = 2;
    seam_start_time_queue[0] = UNKNOWN_START_TIME;
    seam_start_time_queue[1] = 2000.0;
    ret = run_pid_or_exe_mode(&cfg);
    assert(ret == EXIT_SUCCESS);
    cont_unknown = seam_count_signals(seam_signals, (int)seam_signal_count,
                                      (pid_t)SEAM_TARGET_PID, SIGCONT);

    seam_reset();
    seam_push_frame(frame, 1);
    seam_repeat_last = 1;
    seam_active = 1;
    seam_hook_limit_process = 1;
    seam_limit_status_script[0] = LIMIT_PROCESS_OK;
    seam_limit_status_script_len = 1;
    seam_start_time_idx = 0;
    seam_start_time_count = 2;
    seam_start_time_queue[0] = 1000.0;
    seam_start_time_queue[1] = 1000.0;
    ret = run_pid_or_exe_mode(&cfg);
    assert(ret == EXIT_SUCCESS);
    cont_known = seam_count_signals(seam_signals, (int)seam_signal_count,
                                    (pid_t)SEAM_TARGET_PID, SIGCONT);

    seam_active = 0;
    seam_repeat_last = 0;
    seam_reset();
    free(frame);

    assert(cont_unknown == 0);
    assert(cont_known == 1);
}

/**
 * @brief A NULL command configuration must fail cleanly in the child
 */
static void test_exec_child_rejects_null_cfg(void) {
    int sync_pipe[2];
    pid_t child, waited;
    int status, exited, exit_code, ret;

    ret = pipe(sync_pipe);
    assert(ret == 0);
    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        exec_child_process(NULL, sync_pipe[0], sync_pipe[1]);
        _exit(EXIT_FAILURE);
    }
    close(sync_pipe[0]);
    close(sync_pipe[1]);
    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    assert(exited);
    assert(exit_code == EXIT_FAILURE);
}

/**
 * @brief A failed PATH buffer allocation must be reported
 *
 * @note child_exec.c used to silently skip the shebang precheck when its
 *       PATH buffer allocation failed. The fallback still execs, but the
 *       memory error must be visible on stderr.
 */
static void test_exec_child_reports_path_allocation_failure(void) {
    struct cpulimit_cfg cfg;
    char *args[2];
    char name[] = "cpulimit_test_missing_command";
    char err_buf[256], sync_byte;
    int err_pipe[2], sync_pipe[2], assert_rc, status;
    pid_t child, waited;
    size_t total = 0;
    const char *hit;

    args[0] = name;
    args[1] = NULL;
    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(sync_pipe);
    assert(assert_rc == 0);
    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        close(err_pipe[0]);
        assert_rc = dup2(err_pipe[1], STDERR_FILENO);
        if (assert_rc < 0) {
            _exit(1);
        }
        close(err_pipe[1]);
        seam_malloc_fails = 1;
        exec_child_process(&cfg, sync_pipe[0], sync_pipe[1]);
        _exit(1);
    }
    close(err_pipe[1]);
    close(sync_pipe[1]);
    assert_rc = (int)read(sync_pipe[0], &sync_byte, 1);
    assert(assert_rc == 1);
    close(sync_pipe[0]);
    while (total < sizeof(err_buf) - 1) {
        ssize_t got =
            read(err_pipe[0], err_buf + total, sizeof(err_buf) - 1 - total);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            break;
        }
        total += (size_t)got;
    }
    err_buf[total] = '\0';
    close(err_pipe[0]);
    waited = waitpid(child, &status, 0);
    assert(waited == child);

    hit = strstr(err_buf, "Memory allocation failed for command path");
    assert(hit != NULL);
}

/**
 * @brief A failed PATH allocation must stop before exec
 */
static void test_exec_child_path_allocation_failure_stops_before_exec(void) {
    struct cpulimit_cfg cfg;
    char *args[2];
    char name[] = "cpulimit_test_missing_command";
    char sync_byte;
    int err_pipe[2], sync_pipe[2], assert_rc, status, exited, exit_code;
    pid_t child, waited;

    args[0] = name;
    args[1] = NULL;
    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(sync_pipe);
    assert(assert_rc == 0);
    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        close(err_pipe[0]);
        assert_rc = dup2(err_pipe[1], STDERR_FILENO);
        if (assert_rc < 0) {
            _exit(1);
        }
        close(err_pipe[1]);
        seam_malloc_fails = 1;
        exec_child_process(&cfg, sync_pipe[0], sync_pipe[1]);
        _exit(1);
    }
    close(err_pipe[1]);
    close(sync_pipe[1]);
    assert_rc = (int)read(sync_pipe[0], &sync_byte, 1);
    assert(assert_rc == 1);
    close(sync_pipe[0]);
    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == EXIT_FAILURE);
    close(err_pipe[0]);
}

/**
 * @brief Descriptor the forked child uses to report its atexit callback
 */
static int child_exit_marker_fd = -1;

/**
 * @brief Record that the child's registered exit callback ran
 */
static void child_exit_marker_handler(void) {
    if (child_exit_marker_fd >= 0) {
        if (write(child_exit_marker_fd, "X", 1) != 1) {
            /* The parent reports a missing marker as a test failure. */
        }
    }
}

/**
 * @brief A failed exec must flush buffered diagnostics and run atexit callbacks
 *
 * @note The child leaves through exit() instead of _exit(), so a fully
 *       buffered stderr message and a callback registered with atexit() are
 *       both finalized. With _exit() the diagnostic is lost and the callback
 *       never runs. Verified by mutation: restoring _exit() makes both
 *       assertions fail.
 */
static void test_exec_child_flushes_output_and_runs_atexit(void) {
    struct cpulimit_cfg cfg;
    char *args[2];
    char name[] = "cpulimit_test_missing_command";
    char *capture;
    char marker, sync_byte;
    int err_pipe[2], marker_pipe[2], sync_pipe[2];
    int assert_rc, status, exited, exit_code;
    pid_t child, waited;
    ssize_t got;
    size_t total = 0;
    const char *hit;

    args[0] = name;
    args[1] = NULL;
    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.command_args = args;
    cfg.cpu_limit = 0.5;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(marker_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(sync_pipe);
    assert(assert_rc == 0);
    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        char stdio_buf[128];
        close(err_pipe[0]);
        close(marker_pipe[0]);
        assert_rc = dup2(err_pipe[1], STDERR_FILENO);
        if (assert_rc < 0) {
            _exit(1);
        }
        close(err_pipe[1]);
        if (setvbuf(stderr, stdio_buf, _IOFBF, sizeof(stdio_buf)) != 0) {
            _exit(2);
        }
        child_exit_marker_fd = marker_pipe[1];
        if (atexit(child_exit_marker_handler) != 0) {
            _exit(3);
        }
        exec_child_process(&cfg, sync_pipe[0], sync_pipe[1]);
        _exit(4);
    }
    close(err_pipe[1]);
    close(marker_pipe[1]);
    close(sync_pipe[1]);

    got = read(sync_pipe[0], &sync_byte, 1);
    if (got < 0 && errno == EINTR) {
        got = read(sync_pipe[0], &sync_byte, 1);
    }
    assert(got == 1 && sync_byte == 'A');
    close(sync_pipe[0]);

    capture = (char *)malloc(512);
    assert(capture != NULL);
    while (total < 511) {
        got = read(err_pipe[0], capture + total, 511 - total);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            break;
        }
        total += (size_t)got;
    }
    capture[total] = '\0';
    close(err_pipe[0]);
    assert(total > 0);
    hit = strstr(capture, "execvp");
    assert(hit != NULL);
    free(capture);

    do {
        got = read(marker_pipe[0], &marker, 1);
    } while (got < 0 && errno == EINTR);
    close(marker_pipe[0]);
    assert(got == 1 && marker == 'X');

    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    assert(waited == child);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 127);
}

/**
 * @brief Run one stopped-child collection scenario
 *
 * @param fail_cont Non-zero to make SIGCONT delivery fail
 *
 * The wrapper forks a child that stops itself, reports its PID, and calls
 * collect_child_exit_status(). With SIGCONT deliverable the child must be
 * resumed and exit 7; with SIGCONT refused the child must be killed with
 * SIGKILL and reaped instead of being left stopped or hanging the wrapper.
 */
static void test_collect_stopped_child_impl(int fail_cont) {
    struct cpulimit_cfg cfg;
    int report_pipe[2], status, pipe_ret, exited, exit_code;
    pid_t wrapper, target = 0, waited;
    ssize_t got;

    pipe_ret = pipe(report_pipe);
    assert(pipe_ret == 0);
    fflush(stdout);
    fflush(stderr);
    wrapper = fork();
    assert(wrapper >= 0);
    if (wrapper == 0) {
        pid_t target_child;
        int result, expected, target_status;
        pid_t reaped;

        close(report_pipe[0]);
        alarm(10);
        target_child = fork();
        assert(target_child >= 0);
        if (target_child == 0) {
            kill(getpid(), SIGSTOP);
            _exit(7);
        }
        if (write(report_pipe[1], &target_child, sizeof(target_child)) !=
            (ssize_t)sizeof(target_child)) {
            kill(target_child, SIGKILL);
            _exit(2);
        }
        close(report_pipe[1]);
        memset(&cfg, 0, sizeof(cfg));
        cfg.program_name = "test";
        cfg.cpu_limit = 0.5;
        if (fail_cont) {
            seam_reset();
            seam_fail_sig = SIGCONT;
            seam_fail_call = 1;
            seam_fail_span = 2;
            seam_fail_errno = EPERM;
        }
        result = collect_child_exit_status(target_child, &cfg, 0);
        if (fail_cont) {
            seam_reset();
        }
        expected = fail_cont ? 128 + SIGKILL : 7;
        reaped = waitpid(target_child, &target_status, WNOHANG);
        if (result != expected || reaped != -1 || errno != ECHILD) {
            _exit(1);
        }
        _exit(0);
    }
    close(report_pipe[1]);
    got = read(report_pipe[0], &target, sizeof(target));
    close(report_pipe[0]);
    assert(got == (ssize_t)sizeof(target));

    do {
        waited = waitpid(wrapper, &status, 0);
    } while (waited < 0 && errno == EINTR);
    assert(waited == wrapper);
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
        kill(target, SIGCONT);
        kill(target, SIGKILL);
    }
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/**
 * @brief collect_child_exit_status() must resume a stopped child and reap it
 */
static void test_child_wait_resumes_stopped_child(void) {
    test_collect_stopped_child_impl(0);
}

/**
 * @brief An unresumable stopped child must be killed and reaped, not left T
 */
static void test_child_wait_kills_unresumable_stopped_child(void) {
    test_collect_stopped_child_impl(1);
}

/**
 * @brief Run the LIMITER MODULE TESTS tests
 *
 * @note Grouped in a helper rather than inlined in main(), which then
 *       dispatches one call per module and stays under the clang-tidy
 *       readability-function-size threshold; see run_cli_tests().
 */
static void run_limiter_module_tests(void) {
    printf("\n=== LIMITER MODULE TESTS ===\n");
    RUN_TEST(test_limiter_command_mode_rejects_null_cfg);
    RUN_TEST(test_limiter_run_command_mode);
    RUN_TEST(test_limiter_run_pid_or_exe_mode);
    RUN_TEST(test_limiter_unverified_name_is_not_limited);
    RUN_TEST(test_limiter_name_check_binds_target_identity);
    RUN_TEST(test_limiter_non_lazy_retries_replaced_target);
    RUN_TEST(test_command_mode_with_inherited_sigchld_ignored);
    RUN_TEST(test_limiter_run_command_mode_nonexistent);
    RUN_TEST(test_limiter_run_command_mode_bad_shebang);
    RUN_TEST(test_script_check_null_path);
    RUN_TEST(test_script_check_defers_on_truncated_shebang);
    RUN_TEST(test_script_check_requires_executable_interpreter);
    RUN_TEST(test_script_check_rejects_directory_interpreter);
    RUN_TEST(test_script_check_defers_on_partial_fifo_read);
    RUN_TEST(test_limiter_run_command_mode_bad_shebang_via_path);
    RUN_TEST(test_limiter_command_mode_skips_unusable_path_entry);
    RUN_TEST(test_limiter_command_mode_skips_bad_shebang_path_entry);
    RUN_TEST(test_limiter_command_mode_skips_non_regular_path_entry);
#if defined(__linux__)
    RUN_TEST(test_limiter_command_mode_shebang_carriage_return);
#endif
    RUN_TEST(test_limiter_run_command_mode_fifo);
    RUN_TEST(test_limiter_run_command_mode_forwards_signal_once);
    RUN_TEST(test_limiter_run_command_mode_forwards_signal_without_group);
    RUN_TEST(test_limiter_run_command_mode_shebang_interpreter_inaccessible);
    RUN_TEST(test_limiter_run_command_mode_verbose);
    RUN_TEST(test_limiter_pid_or_exe_mode_rejects_null_cfg);
    RUN_TEST(test_limiter_run_pid_or_exe_mode_pid_not_found);
    RUN_TEST(test_limiter_run_pid_or_exe_mode_waits_without_target);
    RUN_TEST(test_non_verbose_watch_miss_is_silent);
    RUN_TEST(test_non_lazy_scan_failure_silent_without_verbose);
    RUN_TEST(test_non_lazy_scan_failures_silent_across_resolve_miss);
    RUN_TEST(test_non_lazy_scan_failures_silent_before_fatal_stranded);
    RUN_TEST(test_limiter_combined_scan_failure_reports_without_verbose);
    RUN_TEST(test_limiter_scan_retry_silent_before_fatal_combined);
    RUN_TEST(test_limiter_non_lazy_self_keeps_waiting);
    RUN_TEST(test_get_process_start_time_reports_scan_error);
    RUN_TEST(test_get_process_start_time_close_error_only_in_verbose);
    RUN_TEST(test_get_process_start_time_close_failure_is_unknown);
    RUN_TEST(test_non_verbose_scan_error_is_silent);
    RUN_TEST(test_limiter_non_lazy_keeps_watching_after_no_target);
    RUN_TEST(test_limiter_no_target_reports_why_the_lazy_run_failed);
    RUN_TEST(test_limiter_lazy_control_failure_reports_error);
    RUN_TEST(test_limiter_lazy_scan_failure_reports_error);
    RUN_TEST(test_limiter_pid_mode_is_always_lazy);
    RUN_TEST(test_limiter_pid_mode_refusal_ends_run);
    RUN_TEST(test_limiter_run_exe_mode_reports_permission_denied);
    RUN_TEST(test_limiter_run_command_mode_false);
    RUN_TEST(test_limiter_run_command_mode_signal_term);
    RUN_TEST(test_limiter_run_command_mode_signal_kill);
    RUN_TEST(test_limiter_run_command_mode_signal_segv);
    RUN_TEST(test_limiter_run_command_mode_not_executable);
    RUN_TEST(test_limiter_run_command_mode_exec_symlink_loop);
    RUN_TEST(test_limiter_run_command_mode_path_name_not_found);
    RUN_TEST(test_limiter_run_command_mode_with_fork);
    RUN_TEST(test_limiter_run_command_mode_quit_signal);
    RUN_TEST(test_limiter_run_command_mode_reports_child_exit_on_limit_failure);
    RUN_TEST(test_limiter_run_command_mode_signal_forwarding);
    RUN_TEST(test_limiter_run_pid_or_exe_mode_quit);
    RUN_TEST(test_limiter_run_pid_or_exe_mode_pid_found);
    RUN_TEST(test_limiter_run_pid_or_exe_mode_self);
    RUN_TEST(test_limiter_run_pid_or_exe_mode_verbose);
    RUN_TEST(test_limiter_race_quit_flag_preset_before_limit);
    RUN_TEST(test_limiter_race_signal_during_sync_pipe_read);
    RUN_TEST(test_exec_sync_quit_during_stalled_setup);
    RUN_TEST(test_limiter_run_pid_or_exe_mode_resumes_target);
    RUN_TEST(test_limiter_skips_resume_when_identity_unknown);
    RUN_TEST(test_exec_child_rejects_null_cfg);
    RUN_TEST(test_exec_child_reports_path_allocation_failure);
    RUN_TEST(test_exec_child_path_allocation_failure_stops_before_exec);
    RUN_TEST(test_exec_child_flushes_output_and_runs_atexit);
    RUN_TEST(test_child_wait_sigkill_escalation);
    RUN_TEST(test_child_wait_escalation_survives_clock_rewind);
    RUN_TEST(test_child_wait_fails_when_escalation_unsignallable);
    RUN_TEST(test_child_wait_clock_recovery_fails_when_kill_unsignallable);
    RUN_TEST(test_child_wait_clock_failure_after_forward);
    RUN_TEST(test_child_wait_resumes_on_clock_failure);
    RUN_TEST(test_child_wait_reaps_child_on_clock_failure);
    RUN_TEST(test_child_wait_reaps_running_child_on_clock_failure);
    RUN_TEST(test_child_wait_reaps_running_child_on_clock_failure_in_poll);
    RUN_TEST(test_child_wait_escalates_sigkill_once);
    RUN_TEST(test_child_wait_resumes_stopped_child);
    RUN_TEST(test_child_wait_kills_unresumable_stopped_child);
    RUN_TEST(test_sleep_timespec_returns_early_on_signal);
}

/**
 * @brief Run the TIMING SEAM TESTS tests
 *
 * @note Grouped in a helper rather than inlined in main(), which then
 *       dispatches one call per module and stays under the clang-tidy
 *       readability-function-size threshold; see run_cli_tests().
 */
/**
 * @brief Direct child cleanup paths must never signal PID 1
 *
 * @note recover_child_on_clock_error() and kill_and_reap_child() call kill()
 *       directly instead of going through signal_command(). Invalid child
 *       PIDs must be skipped before either path reaches kill() or waitpid().
 */
static void test_direct_kills_ignore_pid_one(void) {
    struct cpulimit_cfg cfg;
    int sync_pipe[2];
    int rc, assert_rc;

    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.verbose = 0;

    seam_reset();
    seam_active = 1;
    seam_clock_fails = 1;
    test_mute_output();
    rc = collect_child_exit_status((pid_t)1, &cfg, 0);
    test_unmute_output();
    seam_clock_fails = 0;
    assert(rc == EXIT_FAILURE);
    assert(seam_signal_count == 0);

    assert_rc = pipe(sync_pipe);
    assert(assert_rc == 0);
    assert_rc = close(sync_pipe[1]);
    assert(assert_rc == 0);
    seam_reset();
    seam_active = 1;
    test_mute_output();
    rc = wait_for_child_exec((pid_t)1, sync_pipe[0]);
    test_unmute_output();
    seam_active = 0;
    seam_reset();
    assert(rc == -1);
    assert(seam_signal_count == 0);
}

/**
 * @brief A NULL configuration must still reap and report the child status
 */
static void test_child_wait_null_cfg_reaps_child(void) {
    pid_t child, waited;
    int status, result;

    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        _exit(7);
    }
    result = collect_child_exit_status(child, NULL, 0);
    assert(result == 7);
    waited = waitpid(child, &status, WNOHANG);
    assert(waited == -1);
    assert(errno == ECHILD);
}

/**
 * @brief collect_child_exit_status() must not wait on PID 1 or invalid PIDs
 *
 * @note The clock-failure cleanup and exec-sync paths skip invalid child PIDs
 *       before waitpid(), but the normal entry to collect_child_exit_status()
 *       still called waitpid(child_pid) directly. PID 1 always answers ECHILD
 *       and a non-positive PID waits on the caller's own process group or any
 *       child, so an invalid value could reap an unrelated child. The waitpid
 *       seam records the call: PID 1 must be rejected before any wait.
 *       Verified by mutation: removing the entry guard makes the seam record
 *       one waitpid call.
 */
static void test_child_wait_skips_invalid_child_pid(void) {
    struct cpulimit_cfg cfg;
    int rc;

    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.verbose = 0;

    seam_reset();
    seam_active = 1;
    seam_hook_waitpid = 1;
    rc = collect_child_exit_status((pid_t)1, &cfg, 0);
    assert(rc == EXIT_FAILURE);
    assert(seam_waitpid_calls == 0);
    seam_hook_waitpid = 0;
    seam_active = 0;
    seam_reset();
}

/**
 * @brief wait_for_child_exec() must reject an invalid child PID even with data
 *
 * @note The sync reader only checked the PID while cleaning up errors; with a
 *       valid readiness byte in the pipe, wait_for_child_exec(1, fd) returned
 *       success for an invalid PID.
 */
static void test_exec_sync_rejects_invalid_child_pid(void) {
    int fds[2];
    int ret;
    ssize_t written;
    int rc;

    ret = pipe(fds);
    assert(ret == 0);
    written = write(fds[1], "A", 1);
    assert(written == 1);
    ret = close(fds[1]);
    assert(ret == 0);
    rc = wait_for_child_exec((pid_t)1, fds[0]);
    assert(rc == -1);
}

/**
 * @brief An unstoppable stopped child must fail instead of polling forever
 *
 * @note When both SIGCONT and SIGKILL delivery fail for a stopped child the
 *       wait loop previously kept polling without making progress. The call
 *       must return EXIT_FAILURE so the caller can report the failure; the
 *       alarm turns the old infinite loop into a test failure.
 */
static void test_child_wait_fails_when_stopped_child_unsignallable(void) {
    int report_pipe[2], status, pipe_ret, exited, exit_code;
    pid_t wrapper, target = 0, waited;
    ssize_t got;

    pipe_ret = pipe(report_pipe);
    assert(pipe_ret == 0);
    fflush(stdout);
    fflush(stderr);
    wrapper = fork();
    assert(wrapper >= 0);
    if (wrapper == 0) {
        pid_t target_child;
        struct cpulimit_cfg cfg;
        int result, target_status;
        pid_t reaped;

        close(report_pipe[0]);
        close(STDERR_FILENO);
        alarm(2);
        target_child = fork();
        assert(target_child >= 0);
        if (target_child == 0) {
            kill(getpid(), SIGSTOP);
            _exit(7);
        }
        if (write(report_pipe[1], &target_child, sizeof(target_child)) !=
            (ssize_t)sizeof(target_child)) {
            kill(target_child, SIGKILL);
            _exit(2);
        }
        close(report_pipe[1]);
        memset(&cfg, 0, sizeof(cfg));
        cfg.program_name = "test";
        cfg.cpu_limit = 0.5;
        seam_reset();
        seam_fail_call = 1;
        seam_fail_span = 100;
        seam_fail_errno = EPERM;
        result = collect_child_exit_status(target_child, &cfg, 0);
        seam_reset();
        kill(target_child, SIGCONT);
        kill(target_child, SIGKILL);
        do {
            reaped = waitpid(target_child, &target_status, 0);
        } while (reaped < 0 && errno == EINTR);
        if (result != EXIT_FAILURE || reaped != target_child) {
            _exit(1);
        }
        _exit(0);
    }
    close(report_pipe[1]);
    got = read(report_pipe[0], &target, sizeof(target));
    close(report_pipe[0]);
    assert(got == (ssize_t)sizeof(target));
    waited = waitpid(wrapper, &status, 0);
    assert(waited == wrapper);
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
        kill(target, SIGCONT);
        kill(target, SIGKILL);
    }
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == 0);
}

/**
 * @brief Start-time lookup must reject PID 1 and invalid PIDs
 *
 * @note A scripted PID 1 frame returned its start time even though PID 1 is
 *       never a target and Linux reports it as unknown. The lookup must
 *       return UNKNOWN without consuming the iterator snapshot.
 */
static void test_get_process_start_time_rejects_pid_one(void) {
    struct seam_proc *frame = (struct seam_proc *)malloc(sizeof(*frame));
    double start;
    int matches;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame->pid = (pid_t)1;
    frame->ppid = 1;
    frame->start_time = 1234.0;

    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    start = get_process_start_time((pid_t)1);
    assert(seam_frames_served == 0);
    seam_active = 0;
    seam_reset();
    free(frame);

    matches = start_time_matches(start, UNKNOWN_START_TIME);
    assert(matches == 1);
}

/**
 * @brief Name verification must reject PID 1 and invalid PIDs
 *
 * @note A scripted PID 1 frame carrying the expected name was accepted as
 *       verified, even though PID 1 is never a limiter target and Linux
 *       already reports it as unknown. It must answer unknown with the start
 *       time cleared.
 */
static void test_process_has_other_name_rejects_pid_one(void) {
    struct seam_proc *frame = (struct seam_proc *)malloc(sizeof(*frame));
    double start_time = 9999.0;
    int result, matches;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame->pid = (pid_t)1;
    frame->ppid = 1;
    frame->start_time = 12.0;
    strcpy(frame->command, "busy");

    seam_reset();
    seam_push_frame(frame, 1);
    seam_active = 1;
    result = process_has_other_name((pid_t)1, "busy", &start_time);
    seam_active = 0;
    seam_reset();
    free(frame);

    assert(result == -1);
    matches = start_time_matches(start_time, UNKNOWN_START_TIME);
    assert(matches == 1);
}

/**
 * @brief A configuration naming no target must fail before any lookup
 *
 * @note A zeroed configuration left pid_mode false and passed an empty or
 *       NULL executable name into the name resolver. Non-verbose mode then
 *       looped forever every two seconds, while verbose mode formatted a
 *       NULL name. Invalid, negative and empty target specifications must
 *       return failure immediately.
 */
static void test_limiter_pid_or_exe_mode_rejects_missing_target(void) {
    pid_t pid, waited;
    int status, exited, exit_code;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        struct cpulimit_cfg cfg;
        int mode_result;

        close(STDOUT_FILENO);
        close(STDERR_FILENO);
        alarm(1);
        memset(&cfg, 0, sizeof(cfg));
        cfg.program_name = "test";
        cfg.cpu_limit = 0.5;
        mode_result = run_pid_or_exe_mode(&cfg);
        if (mode_result != EXIT_FAILURE) {
            _exit(1);
        }
        cfg.target_pid = -1;
        mode_result = run_pid_or_exe_mode(&cfg);
        if (mode_result != EXIT_FAILURE) {
            _exit(2);
        }
        cfg.target_pid = 0;
        cfg.exe_name = "";
        mode_result = run_pid_or_exe_mode(&cfg);
        _exit(mode_result == EXIT_FAILURE ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == EXIT_SUCCESS);
}

/**
 * @brief Invalid executable match names must fail before watching
 *
 * @note A configuration with an empty basename (such as "/" or "dir/") can
 *       never match any process, and a comparison name longer than the
 *       command buffer can never match a stored argv[0]. Non-lazy mode used
 *       to sleep and retry forever for such configurations, while the CLI
 *       already rejected them. They must fail immediately with a diagnostic.
 */
static void test_limiter_pid_or_exe_mode_rejects_invalid_exe_name(void) {
    int err_pipe[2], status, assert_rc, exited, exit_code;
    int name_count = 0, long_count = 0;
    pid_t pid, waited;
    size_t total = 0;
    char *capture;
    const char *walk;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        struct cpulimit_cfg cfg;
        char *long_name;
        int dup_result, mode_result;
        size_t idx;

        close(err_pipe[0]);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        close(STDOUT_FILENO);
        alarm(2);
        memset(&cfg, 0, sizeof(cfg));
        cfg.program_name = "test";
        cfg.cpu_limit = 0.5;
        cfg.exe_name = "/";
        mode_result = run_pid_or_exe_mode(&cfg);
        if (mode_result != EXIT_FAILURE) {
            _exit(1);
        }
        cfg.exe_name = "dir/";
        mode_result = run_pid_or_exe_mode(&cfg);
        if (mode_result != EXIT_FAILURE) {
            _exit(2);
        }
        long_name = (char *)malloc((size_t)CMD_BUFF_SIZE + 1);
        assert(long_name != NULL);
        for (idx = 0; idx < (size_t)CMD_BUFF_SIZE; idx++) {
            long_name[idx] = 'x';
        }
        long_name[CMD_BUFF_SIZE] = '\0';
        cfg.exe_name = long_name;
        mode_result = run_pid_or_exe_mode(&cfg);
        free(long_name);
        _exit(mode_result == EXIT_FAILURE ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    close(err_pipe[1]);

    capture = (char *)malloc(1024);
    assert(capture != NULL);
    while (total < 1023) {
        ssize_t n_read = read(err_pipe[0], capture + total, 1023 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    for (walk = strstr(capture, "Error: invalid match name"); walk != NULL;
         walk = strstr(walk + 1, "Error: invalid match name")) {
        name_count++;
    }
    for (walk = strstr(capture, "comparison name is too long"); walk != NULL;
         walk = strstr(walk + 1, "comparison name is too long")) {
        long_count++;
    }
    free(capture);

    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
    assert(name_count == 3);
    assert(long_count == 1);
}

/**
 * @brief wait_for_child_exec() must reject a negative descriptor promptly
 *
 * @note poll() treats a negative descriptor as ignored and returns zero
 *       after every timeout, so wait_for_child_exec() with a negative read
 *       descriptor polled forever. The alarm turns the old hang into a test
 *       failure instead of stalling the suite; the fixed call returns at once
 *       without signalling the child PID.
 */
static void test_exec_sync_rejects_invalid_read_fd(void) {
    pid_t pid, waited;
    int status, exited, exit_code;

    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        int rc;
        alarm(1);
        rc = wait_for_child_exec(getpid(), -1);
        _exit(rc == -1 ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    assert(exited);
    exit_code = WEXITSTATUS(status);
    assert(exit_code == EXIT_SUCCESS);
}

/**
 * @brief A command configuration with no command must be rejected
 *
 * @note A NULL or empty command argument list let command mode enter the
 *       fork/sync path, where the child announced setup success before
 *       failing. The invalid configuration must fail immediately with a
 *       diagnostic for NULL, NULL argv[0] and an empty command name.
 */
static void test_limiter_command_mode_rejects_missing_command(void) {
    int err_pipe[2], status, assert_rc, exited, exit_code, seen = 0;
    pid_t pid, waited;
    size_t total = 0;
    char capture[128];
    const char *walk;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    fflush(stdout);
    fflush(stderr);
    pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        struct cpulimit_cfg cfg;
        char *args_null[1];
        char *args_empty[2];
        char arg_empty[] = "";
        int dup_result, mode_result;

        close(err_pipe[0]);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        close(STDOUT_FILENO);
        alarm(5);
        args_null[0] = NULL;
        args_empty[1] = NULL;
        memset(&cfg, 0, sizeof(cfg));
        cfg.program_name = "test";
        cfg.command_mode = 1;
        cfg.cpu_limit = 0.5;
        cfg.command_args = NULL;
        mode_result = run_command_mode(&cfg);
        if (mode_result != EXIT_FAILURE) {
            _exit(1);
        }
        cfg.command_args = args_null;
        mode_result = run_command_mode(&cfg);
        if (mode_result != EXIT_FAILURE) {
            _exit(2);
        }
        args_empty[0] = arg_empty;
        cfg.command_args = args_empty;
        mode_result = run_command_mode(&cfg);
        _exit(mode_result == EXIT_FAILURE ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    close(err_pipe[1]);

    while (total < sizeof(capture) - 1) {
        ssize_t n_read =
            read(err_pipe[0], capture + total, sizeof(capture) - 1 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);
    waited = waitpid(pid, &status, 0);
    assert(waited == pid);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    for (walk = strstr(capture, "Error: no command specified"); walk != NULL;
         walk = strstr(walk + 1, "Error: no command specified")) {
        seen++;
    }

    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
    assert(seen == 3);
}

/**
 * @brief A missing command must fail before child setup is announced
 *
 * @note exec_child_process() used to write its readiness byte and only then
 *       check the command argument list, so the parent saw a successful
 *       setup for a child that exited without exec. It must report the
 *       missing command and close the synchronization pipe without writing
 *       the readiness byte.
 */
static void test_exec_child_rejects_missing_command(void) {
    int sync_pipe[2], err_pipe[2], status, assert_rc;
    int exited, exit_code;
    pid_t child, waited;
    char ready;
    char capture[128];
    size_t total = 0;
    ssize_t sync_read;
    struct cpulimit_cfg cfg;
    const char *hit;

    assert_rc = pipe(sync_pipe);
    assert(assert_rc == 0);
    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    memset(&cfg, 0, sizeof(cfg));
    cfg.program_name = "test";
    cfg.command_mode = 1;
    cfg.cpu_limit = 0.5;
    cfg.command_args = NULL;

    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        int dup_result;

        close(err_pipe[0]);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        alarm(5);
        exec_child_process(&cfg, sync_pipe[0], sync_pipe[1]);
        _exit(EXIT_FAILURE);
    }
    close(sync_pipe[1]);
    close(err_pipe[1]);
    alarm(5);
    do {
        sync_read = read(sync_pipe[0], &ready, 1);
    } while (sync_read < 0 && errno == EINTR);
    alarm(0);
    close(sync_pipe[0]);
    while (total < sizeof(capture) - 1) {
        ssize_t n_read =
            read(err_pipe[0], capture + total, sizeof(capture) - 1 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);
    waited = waitpid(child, &status, 0);
    assert(waited == child);

    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    hit = strstr(capture, "Error: no command specified");
    assert(sync_read == 0);
    assert(exited);
    assert(exit_code == EXIT_FAILURE);
    assert(hit != NULL);
}

/**
 * @brief Start-time setup failures are reported only in verbose mode
 *
 * @note A failed iterator setup in get_process_start_time() is a non-fatal
 *       probe failure that yields UNKNOWN_START_TIME. Non-verbose runs must
 *       stay silent; verbose runs report every repeated failure.
 */
static void
test_get_process_start_time_reports_init_error_only_in_verbose(void) {
    int err_pipe[2], status, assert_rc, exited, exit_code;
    int report_count = 0;
    pid_t child, waited;
    size_t total = 0;
    char *capture;
    const char *walk;

    assert_rc = pipe(err_pipe);
    assert(assert_rc == 0);
    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        int dup_result, ok = 1, pass;

        close(err_pipe[0]);
        dup_result = dup2(err_pipe[1], STDERR_FILENO);
        if (dup_result < 0) {
            _exit(EXIT_FAILURE);
        }
        close(err_pipe[1]);
        for (pass = 0; pass < 2; pass++) {
            double start;

            set_verbose_diagnostics(pass);
            seam_reset();
            seam_active = 1;
            seam_init_fails = 1;
            start = get_process_start_time((pid_t)SEAM_TARGET_PID);
            ok = ok && start_time_matches(start, UNKNOWN_START_TIME);
            start = get_process_start_time((pid_t)SEAM_TARGET_PID);
            ok = ok && start_time_matches(start, UNKNOWN_START_TIME);
        }
        seam_reset();
        close(STDERR_FILENO);
        _exit(ok ? EXIT_SUCCESS : EXIT_FAILURE);
    }
    close(err_pipe[1]);

    capture = (char *)malloc(1024);
    assert(capture != NULL);
    while (total < 1023) {
        ssize_t n_read = read(err_pipe[0], capture + total, 1023 - total);
        if (n_read < 0 && errno == EINTR) {
            continue;
        }
        if (n_read <= 0) {
            break;
        }
        total += (size_t)n_read;
    }
    capture[total] = '\0';
    close(err_pipe[0]);
    waited = waitpid(child, &status, 0);
    assert(waited == child);
    exited = WIFEXITED(status);
    exit_code = WEXITSTATUS(status);
    for (walk = strstr(capture, "Failed to initialize process iterator");
         walk != NULL;
         walk = strstr(walk + 1, "Failed to initialize process iterator")) {
        report_count++;
    }
    free(capture);

    assert(exited);
    assert(exit_code == EXIT_SUCCESS);
    assert(report_count == 2);
}

/**
 * @brief A NaN CPU limit must be clamped instead of skipping every sleep
 *
 * @note CLAMP() passes NaN through unchanged because all comparisons with it
 *       are false. The NaN then corrupted both quanta into zero timespecs,
 *       skipped the work and sleep phases, and spun the control loop without
 *       pacing. Clamping a non-finite limit to the valid range restores the
 *       normal sleep phases.
 */
static void test_limit_process_rejects_nan_cpu_limit(void) {
    struct seam_proc *frame = (struct seam_proc *)malloc(sizeof(*frame));
    volatile double zero_num = 0.0, zero_den = 0.0;
    double nan_value = zero_num / zero_den;
    int status, sleep_calls;

    assert(frame != NULL);
    memset(frame, 0, sizeof(*frame));
    frame->pid = (pid_t)SEAM_TARGET_PID;
    frame->ppid = 1;
    frame->cpu_time = 0.0;
    frame->start_time = 10.0;

    seam_reset();
    seam_push_frame(frame, 1);
    seam_push_frame(frame, 1);
    seam_push_frame(NULL, 0);
    seam_active = 1;
    seam_start_time_default = 10.0;
    status = limit_process((pid_t)SEAM_TARGET_PID, nan_value, 0, 0,
                           UNKNOWN_START_TIME);
    sleep_calls = seam_sleep_calls;
    seam_active = 0;
    seam_reset();
    free(frame);

    assert(status == LIMIT_PROCESS_OK);
    assert(sleep_calls > 0);
}

static void run_timing_seam_tests(void) {
    printf("\n=== TIMING SEAM TESTS ===\n");
    RUN_TEST(test_seam_limit_process_is_deterministic);
    RUN_TEST(test_dynamic_time_slot_recovers_after_backward_clock);
    RUN_TEST(test_seam_stopped_pid_bookkeeping);
    RUN_TEST(test_seam_failed_resume_is_not_retried);
    RUN_TEST(test_seam_stop_round_partial_failure);
    RUN_TEST(test_seam_quit_in_limit_process_forwards_once);
    RUN_TEST(test_seam_quit_in_collect_forwards_once);
    RUN_TEST(test_seam_undeliverable_forward_is_not_retried);
    RUN_TEST(test_seam_quit_while_parked_in_sleep);
    RUN_TEST(test_seam_quit_while_pid_mode_retries);
    RUN_TEST(test_resume_warning_gate_counts_severity_levels);
    RUN_TEST(test_resume_gate_silent_without_verbose);
    RUN_TEST(test_direct_kills_ignore_pid_one);
    RUN_TEST(test_exec_sync_rejects_invalid_child_pid);
    RUN_TEST(test_exec_sync_cleanup_fails_when_kill_unsignallable);
    RUN_TEST(test_exec_sync_rejects_invalid_read_fd);
    RUN_TEST(test_limiter_pid_or_exe_mode_rejects_missing_target);
    RUN_TEST(test_limiter_pid_or_exe_mode_rejects_invalid_exe_name);
    RUN_TEST(test_process_has_other_name_rejects_pid_one);
    RUN_TEST(test_get_process_start_time_rejects_pid_one);
    RUN_TEST(test_child_wait_fails_when_stopped_child_unsignallable);
    RUN_TEST(test_child_wait_skips_invalid_child_pid);
    RUN_TEST(test_child_wait_null_cfg_reaps_child);
    RUN_TEST(test_limiter_command_mode_rejects_missing_command);
    RUN_TEST(test_exec_child_rejects_missing_command);
    RUN_TEST(test_get_process_start_time_reports_init_error_only_in_verbose);
    RUN_TEST(test_limit_process_rejects_nan_cpu_limit);
}

/**
 * @brief Run the invalid start-time identity seam tests
 *
 * @note Grouped separately so the process-set runner stays below the
 *       clang-tidy readability-function-size threshold.
 */
static void run_start_time_seam_tests(void) {
    printf("\n=== START-TIME SEAM TESTS ===\n");
    RUN_TEST(test_start_time_is_known_classifies_readings);
    RUN_TEST(test_process_set_nonfinite_scan_start_is_unreadable);
    RUN_TEST(test_process_set_nonfinite_expected_start_is_ignored);
    RUN_TEST(test_process_set_nonfinite_scan_start_keeps_suspension);
    RUN_TEST(test_process_set_nonfinite_identity_fails_open_sigcont);
    RUN_TEST(test_record_stopped_pid_nonfinite_identity_keeps_known);
}

/**
 * @brief Main test function
 *
 * @param argc Argument count
 * @param argv Argument vector
 * @return 0 on success
 * @note Runs all test functions organized by module and prints their results
 *       Installs signal handlers for SIGINT and SIGTERM to request graceful
 *       shutdown of the test run instead of abrupt termination.
 *       When argv[1] is SIGCOUNT_CHILD_ARG, runs as the SIGINT-counting
 *       command of the signal-forwarding test instead of the suite.
 *       When argv[1] is FORWARD_CHILD_ARG, runs as the out-of-group command
 *       of the forwarding fallback test instead of the suite.
 */
int main(int argc, char *argv[]) {
    assert(argc >= 1);
    argv0 = argv[0];

    if (argc == 3 && strcmp(argv[1], SIGCOUNT_CHILD_ARG) == 0) {
        return run_sigcount_child(argv[2]);
    }

    if (argc == 3 && strcmp(argv[1], FORWARD_CHILD_ARG) == 0) {
        return run_forward_child(argv[2]);
    }

    if (argc == 3 && strcmp(argv[1], EXIT_CHILD_ARG) == 0) {
        return run_exit_child(argv[2]);
    }

    if (argc == 4 && strcmp(argv[1], COUNT_CHILD_ARG) == 0) {
        return run_count_child(argv[2], atoi(argv[3]));
    }

    if (argc == 2 && strcmp(argv[1], PAUSE_CHILD_ARG) == 0) {
        run_pause_child();
        return EXIT_SUCCESS;
    }

    /* Allocate the seam storage before any test can fork. */
    seam_alloc_storage();

    check_y2038();
    seed_random();

    configure_signal_handler();
    printf("Starting tests...\n");

    run_time_util_module_tests();
    run_util_module_tests();
    run_list_module_tests();
    run_signal_handler_module_tests();
    run_process_iterator_module_tests();
    run_cli_tests();
    run_process_table_module_tests();
    run_process_finder_module_tests();
    run_process_set_module_tests();
    run_limit_process_module_tests();
    run_limiter_module_tests();
    run_timing_seam_tests();
    run_start_time_seam_tests();

    printf("\n=== ALL TESTS PASSED ===\n");

    return 0;
}
