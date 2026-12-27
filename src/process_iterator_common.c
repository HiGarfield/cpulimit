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

#include <errno.h>
#include <float.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

/**
 * @brief Reporting streak state for iterator failures.
 */
static int process_read_error_reported = 0;
static int start_time_alloc_reported = 0;
static int start_time_scan_error_reported = 0;
static int start_time_close_error_reported = 0;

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
 * @brief Report a failed process read once per consecutive error streak.
 *
 * @param result Classified read result.
 * @param context Failed operation name for perror().
 *
 * @note A benign classification ends the streak. The caller preserves errno
 *       until this call so perror() names the failure.
 */
void report_process_read_error(int result, const char *context) {
    if (result == PROCESS_ITER_ERROR) {
        if (context != NULL && !process_read_error_reported) {
            perror(context);
            process_read_error_reported = 1;
        }
    } else {
        process_read_error_reported = 0;
    }
}

/**
 * @brief End the current process read-error reporting streak.
 */
void clear_process_read_error_streak(void) {
    process_read_error_reported = 0;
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
 */
int start_time_matches(double a, double b) {
    double diff = a - b;
    double scale = a < 0.0 ? -a : a;
    double other = b < 0.0 ? -b : b;
    double tol;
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
 * @note Used to confirm a PID still names the same process. A hard scan
 *       error is reported once per streak and still yields
 *       UNKNOWN_START_TIME. A failed iterator close is likewise reported once
 *       per streak and invalidates the reading.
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
        if (!start_time_alloc_reported) {
            fprintf(stderr,
                    "Memory allocation failed for the process start-time "
                    "probe\n");
            start_time_alloc_reported = 1;
        }
        return UNKNOWN_START_TIME;
    }
    start_time_alloc_reported = 0;
    memset(&filter, 0, sizeof(filter));
    filter.pid = pid;
    if (init_process_iterator(&iter, &filter) != 0) {
        free(proc);
        return UNKNOWN_START_TIME;
    }
    scan_rc = get_next_process(&iter, proc);
    while (scan_rc == 0) {
        if (proc->pid == pid) {
            result = proc->start_time;
            break;
        }
        scan_rc = get_next_process(&iter, proc);
    }
    if (scan_rc == PROCESS_ITER_ERROR) {
        if (!start_time_scan_error_reported) {
            fprintf(
                stderr,
                "Failed to read start time for PID %ld: process scan error\n",
                (long)pid);
            start_time_scan_error_reported = 1;
        }
    } else {
        start_time_scan_error_reported = 0;
    }
    if (close_process_iterator(&iter) != 0) {
        if (!start_time_close_error_reported) {
            fprintf(stderr, "Failed to close process iterator\n");
            start_time_close_error_reported = 1;
        }
        result = UNKNOWN_START_TIME;
    } else {
        start_time_close_error_reported = 0;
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
