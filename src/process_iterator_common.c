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

#include "process_iterator.h"
#include "util.h"

#include <errno.h>
#include <float.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

/**
 * @brief Classify a failed errno-backed process-table read on all platforms.
 *
 * @return -1 for a process that is gone or normally inaccessible, or
 *         PROCESS_ITER_ERROR for a resource or I/O failure.
 *
 * @note Backends call this immediately after a failed query, while errno
 *       still describes it. Empty and short platform payloads are normal
 *       process-lifetime races; other errors such as ENOMEM, EMFILE and EIO
 *       end the scan. Local allocation and path failures return
 *       PROCESS_ITER_ERROR directly.
 */
int classify_process_read_error(void) {
    switch (errno) {
    case 0:
    case ENOENT:
    case ESRCH:
    case EACCES:
    case EPERM:
    case EINVAL:
        return -1;
    default:
        return PROCESS_ITER_ERROR;
    }
}

/**
 * @brief Report a failed process read in verbose mode.
 *
 * @param result Classified read result.
 * @param context Failed operation name for perror().
 *
 * @note A non-verbose run stays silent: the failure is a handled per-scan
 *       condition, and only the caller's fatal outcome (if any) is printed.
 *       A verbose run reports every hard failure. The caller preserves errno
 *       until this call so perror() names the failure.
 */
void report_process_read_error(int result, const char *context) {
    if (result == PROCESS_ITER_ERROR && context != NULL &&
        verbose_diagnostics_enabled()) {
        perror(context);
    }
}

/**
 * @brief Compare two process start times for approximate equality.
 *
 * @param a First start time, or UNKNOWN_START_TIME.
 * @param b Second start time, or UNKNOWN_START_TIME.
 * @return 1 when the readings are approximately equal, 0 otherwise.
 *
 * @note Shared by PID-reuse checks so both use one definition of "same
 *       process". Callers must handle UNKNOWN_START_TIME themselves.
 *       Non-finite readings (NaN or infinity) never match.
 */
int start_time_matches(double a, double b) {
    double diff, scale, other, tol;
    if (!(a >= -DBL_MAX && a <= DBL_MAX) || !(b >= -DBL_MAX && b <= DBL_MAX)) {
        return 0;
    }
    diff = a - b;
    scale = a < 0.0 ? -a : a;
    other = b < 0.0 ? -b : b;
    if (other > scale) {
        scale = other;
    }
    /* Scale the tolerance so a one-ULP drift still compares equal. */
    tol = DBL_EPSILON * scale;
    if (tol < DBL_EPSILON) {
        tol = DBL_EPSILON;
    }
    return diff >= -tol && diff <= tol;
}

/**
 * @brief Tell whether a start-time reading names a real identity.
 *
 * @param value Start time in seconds, or UNKNOWN_START_TIME.
 * @return 1 when value is a finite non-negative reading, 0 for the unknown
 *         sentinel or an invalid reading (negative, NaN or infinite).
 *
 * @note Real start times are non-negative. Consumers that need a usable
 *       identity must use this predicate instead of comparing against
 *       UNKNOWN_START_TIME, because a non-finite value never matches.
 */
int start_time_is_known(double value) {
    return value >= 0.0 && value <= DBL_MAX;
}

/**
 * @brief Determine whether a PID satisfies the iterator filter.
 *
 * @param pid PID to evaluate.
 * @param filter Filter criteria.
 * @return 1 when the PID matches, 0 otherwise or when filter is NULL.
 *
 * A match is the filter PID itself, or a descendant when include_children
 * is set; a zero filter PID matches every process.
 */
int process_matches_filter(pid_t pid, const struct process_filter *filter) {
    if (filter == NULL) {
        return 0;
    }
    if (filter->pid == 0) {
        return 1;
    }
    if (pid == filter->pid) {
        return 1;
    }
    if (filter->include_children) {
        return is_child_of(pid, filter->pid);
    }
    return 0;
}

/**
 * @brief Read the start time of one process.
 *
 * @param pid PID to query.
 * @return Start time in seconds, or UNKNOWN_START_TIME when unavailable.
 *
 * @note Used to confirm a PID still names the same process. Allocation,
 *       iterator setup, hard scan and close failures are non-fatal probe
 *       failures: they yield UNKNOWN_START_TIME and are reported only in
 *       verbose mode. A failed close also invalidates any reading already
 *       taken. PID 1 and invalid non-positive PIDs always yield
 *       UNKNOWN_START_TIME.
 */
double get_process_start_time(pid_t pid) {
    struct process_iterator iter;
    struct process_filter filter;
    struct process *proc;
    double result = UNKNOWN_START_TIME;
    int scan_rc;

    if (pid <= 1) {
        return UNKNOWN_START_TIME;
    }
    proc = (struct process *)malloc(sizeof(*proc));
    if (proc == NULL) {
        if (verbose_diagnostics_enabled()) {
            fprintf(stderr,
                    "Memory allocation failed for the process start-time "
                    "probe\n");
        }
        return UNKNOWN_START_TIME;
    }
    memset(&filter, 0, sizeof(filter));
    filter.pid = pid;
    if (init_process_iterator(&iter, &filter) != 0) {
        if (verbose_diagnostics_enabled()) {
            fprintf(stderr, "Failed to initialize process iterator\n");
        }
        free(proc);
        return UNKNOWN_START_TIME;
    }
    scan_rc = get_next_process(&iter, proc);
    while (scan_rc == 0) {
        if (proc->pid == pid) {
            if (start_time_is_known(proc->start_time)) {
                result = proc->start_time;
            }
            break;
        }
        scan_rc = get_next_process(&iter, proc);
    }
    if (scan_rc == PROCESS_ITER_ERROR) {
        if (verbose_diagnostics_enabled()) {
            fprintf(
                stderr,
                "Failed to read start time for PID %ld: process scan error\n",
                (long)pid);
        }
    }
    if (close_process_iterator(&iter) != 0) {
        if (verbose_diagnostics_enabled()) {
            fprintf(stderr, "Failed to close process iterator\n");
        }
        result = UNKNOWN_START_TIME;
    }
    free(proc);
    return result;
}

/**
 * @brief Walk a parent chain using a platform-specific lookup.
 *
 * @param get_parent Reads one process's parent.
 * @param context Handle passed back to get_parent.
 * @param child_pid PID to test.
 * @param parent_pid PID of the potential ancestor.
 * @return 1 when parent_pid is in the ancestry chain, 0 otherwise.
 *
 * @note Shared by every backend; see is_child_of().
 */
int is_child_of_via(process_get_parent_fn get_parent,
                    /* cppcheck-suppress funcArgNamesDifferentUnnamed */
                    void *context, pid_t child_pid, pid_t parent_pid) {
    unsigned depth = 0;
    if (get_parent == NULL || child_pid <= 1 || parent_pid <= 0 ||
        child_pid == parent_pid) {
        return 0;
    }
    while (child_pid > 1 && child_pid != parent_pid) {
        pid_t next_ppid;
        /* Bound the walk against PID-reuse cycles. */
        if (depth++ >= IS_CHILD_MAX_DEPTH) {
            return 0;
        }
        next_ppid = get_parent(context, child_pid);
        /* Retry once: a transient lookup failure is not a broken chain. */
        if (next_ppid <= 0) {
            next_ppid = get_parent(context, child_pid);
        }
        /* A non-positive or self parent ends the walk. */
        if (next_ppid <= 0 || next_ppid == child_pid) {
            return 0;
        }
        child_pid = next_ppid;
    }
    return child_pid == parent_pid;
}
