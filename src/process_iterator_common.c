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
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

/* One report per message keeps different iterator failures visible. */
static int start_time_scan_error_reported = 0;
static int start_time_close_error_reported = 0;
static char *last_iterator_diagnostic = NULL;
static int iterator_diagnostic_cleanup_registered = 0;
static int process_read_error_reported = 0;

/**
 * @brief Free the retained diagnostic key and clear the streak.
 */
static void release_last_iterator_diagnostic(void) {
    free(last_iterator_diagnostic);
    last_iterator_diagnostic = NULL;
}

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
    int result;
    switch (errno) {
    case 0:
    case ENOENT:
    case ESRCH:
    case EACCES:
    case EPERM:
    case EINVAL:
        result = -1;
        break;
    default:
        result = PROCESS_ITER_ERROR;
        break;
    }
    if (result != PROCESS_ITER_ERROR) {
        process_read_error_reported = 0;
    }
    return result;
}

void report_iterator_diagnostic(const char *message) {
    size_t length, size_max;
    char *copy;
    if (message == NULL || message[0] == '\0') {
        return;
    }
    length = strlen(message);
    if (last_iterator_diagnostic != NULL &&
        strlen(last_iterator_diagnostic) == length &&
        strcmp(message, last_iterator_diagnostic) == 0) {
        return;
    }
    size_max = 0;
    size_max--;
    if (length >= size_max) {
        release_last_iterator_diagnostic();
        fprintf(stderr, "%s\n", message);
        return;
    }
    copy = (char *)malloc(length + 1);
    if (copy == NULL) {
        /* Without a key the next identical message will print again. */
        release_last_iterator_diagnostic();
        fprintf(stderr, "%s\n", message);
        return;
    }
    memcpy(copy, message, length + 1);
    free(last_iterator_diagnostic);
    last_iterator_diagnostic = copy;
    if (!iterator_diagnostic_cleanup_registered &&
        atexit(release_last_iterator_diagnostic) == 0) {
        iterator_diagnostic_cleanup_registered = 1;
    }
    fprintf(stderr, "%s\n", message);
}

void clear_iterator_diagnostic_streak(void) {
    release_last_iterator_diagnostic();
}

void report_process_read_error(int result, const char *context) {
    if (result == PROCESS_ITER_ERROR && !process_read_error_reported) {
        perror(context);
        process_read_error_reported = 1;
    }
}

void clear_process_read_error_streak(void) {
    process_read_error_reported = 0;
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
 *       per streak and does not change the reading.
 */
double get_process_start_time(pid_t pid) {
    struct process_iterator iter;
    struct process_filter filter;
    struct process *proc;
    double result = UNKNOWN_START_TIME;
    int scan_rc;

    if (pid <= 0) {
        return UNKNOWN_START_TIME;
    }
    proc = (struct process *)malloc(sizeof(*proc));
    if (proc == NULL) {
        report_allocation_failure(
            "Memory allocation failed for the process start-time probe");
        return UNKNOWN_START_TIME;
    }
    clear_allocation_failure_streak(
        "Memory allocation failed for the process start-time probe");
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
        /* A completed scan ends the streak, so a later error is new. */
        start_time_scan_error_reported = 0;
    }
    /* A failed close does not change the reading already taken. */
    if (close_process_iterator(&iter) != 0) {
        if (!start_time_close_error_reported) {
            fprintf(stderr, "Failed to close process iterator\n");
            start_time_close_error_reported = 1;
        }
    } else {
        /* A completed close ends the streak, so a later error is new. */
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
    if (child_pid <= 1 || parent_pid <= 0 || child_pid == parent_pid) {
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
