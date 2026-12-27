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
 *
 * Author of this macOS process iterator: Simon Sigurdhsson
 */

#ifdef __APPLE__

#ifndef CPULIMIT_PROCESS_ITERATOR_APPLE_C
#define CPULIMIT_PROCESS_ITERATOR_APPLE_C

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "process_iterator.h"

#include <errno.h>
#include <libproc.h>
#include <limits.h>
#include <mach/mach_time.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/proc.h>
#include <sys/sysctl.h>
#include <sys/types.h>

/**
 * @brief Non-zero after an iterator setup failure was reported.
 */
static int iterator_error_reported = 0;

/**
 * @brief Report an iterator setup failure once per consecutive streak.
 *
 * @param message Diagnostic to print when the streak starts.
 */
static void report_iterator_error(const char *message) {
    if (!iterator_error_reported) {
        fprintf(stderr, "%s\n", message);
        iterator_error_reported = 1;
    }
}

/**
 * @brief Initialize a process iterator with the given filter.
 *
 * @param iter Iterator to initialize.
 * @param filter Filter criteria, which must stay valid during iteration.
 * @return 0 on success, -1 on a NULL argument, an allocation failure or a
 *         backend-specific initialization error; never calls exit().
 *
 * @note The filter pointer is stored until close_process_iterator().
 */
int init_process_iterator(struct process_iterator *iter,
                          const struct process_filter *filter) {
    const int max_retries = 5, min_buffer_size = 1024 * (int)sizeof(pid_t);
    int buffer_size, retries, success = 0;

    if (iter == NULL || filter == NULL) {
        return -1;
    }
    memset(iter, 0, sizeof(*iter));
    iter->filter = filter;

    /* A single PID without children needs no snapshot. */
    if (filter->pid != 0 && !filter->include_children) {
        iter->proc_count = 1;
        iterator_error_reported = 0;
        return 0;
    }
    buffer_size = proc_listpids(PROC_ALL_PIDS, 0, NULL, 0);
    if (buffer_size < min_buffer_size) {
        buffer_size = min_buffer_size;
    }
    /* Retry with a larger buffer if the table changed between calls. */
    for (retries = 0; retries < max_retries; retries++) {
        int bytes;

        iter->pid_list = (pid_t *)malloc((size_t)buffer_size);
        if (iter->pid_list == NULL) {
            report_iterator_error(
                "Memory allocation failed for the process list");
            break;
        }

        bytes = proc_listpids(PROC_ALL_PIDS, 0, iter->pid_list, buffer_size);
        if (bytes <= 0) {
            report_iterator_error("proc_listpids returned no process list");
            break;
        }
        if (bytes < buffer_size) {
            iter->proc_count = bytes / (int)sizeof(pid_t);
            success = 1;
            break;
        }

        free(iter->pid_list);
        iter->pid_list = NULL;
        if (buffer_size > INT_MAX / 2) {
            break;
        }
        buffer_size *= 2;
    }

    if (!success) {
        close_process_iterator(iter);
        return -1;
    }
    iterator_error_reported = 0;
    return 0;
}

/**
 * @brief Convert Mach absolute time to milliseconds.
 *
 * @param platform_time Time in Mach ticks.
 * @return Time in milliseconds.
 *
 * @note Caches the timebase ratio from mach_timebase_info().
 */
static double platform_time_to_ms(double platform_time) {
    static int initialized = 0;
    static double timebase_factor = 1.0; /* Default: 1 ns per tick. */
    if (!initialized) {
        mach_timebase_info_data_t timebase_info;
        if (mach_timebase_info(&timebase_info) == KERN_SUCCESS) {
            timebase_factor =
                (double)timebase_info.numer / (double)timebase_info.denom;
        }
        initialized = 1;
    }
    return platform_time * timebase_factor / 1e6;
}

/**
 * @brief Read argv[0] of a process through KERN_PROCARGS2.
 *
 * @param pid PID to query.
 * @param buf Destination buffer.
 * @param bufsize Size of buf, must be positive.
 * @param truncated Set when argv[0] is longer than the destination buffer.
 * @return 0 on success, -1 when the process should be skipped, or
 *         PROCESS_ITER_ERROR for a resource or I/O failure.
 *
 * @note A long argv[0] is truncated and marked unusable for name matching.
 */
static int get_proc_argv0(pid_t pid, char *buf, size_t bufsize,
                          int *truncated) {
    int mib[3] = {CTL_KERN, KERN_PROCARGS2},
        mib_argmax[2] = {CTL_KERN, KERN_ARGMAX}, argmax = 0;
    size_t size, payload_size, argv0_len;
    char *procargs;
    const char *sp, *end, *nul;
    int read_result;

    if (buf == NULL || bufsize == 0) {
        return -1;
    }

    mib[2] = (int)pid;

    size = sizeof(argmax);
    /* sysctl() reports the bytes written; guard against a short read. */
    if (sysctl(mib_argmax, 2, &argmax, &size, NULL, 0) != 0) {
        read_result = classify_process_read_error();
        report_process_read_error(read_result, "sysctl(KERN_ARGMAX)");
        return read_result;
    }
    if (size != sizeof(argmax) || argmax <= 0) {
        return -1;
    }

    /* Reserve sizeof(int) for argc in KERN_PROCARGS2. */
    payload_size = (size_t)argmax + sizeof(int);
    procargs = (char *)malloc(payload_size);
    if (procargs == NULL) {
        return PROCESS_ITER_ERROR;
    }

    size = payload_size;
    if (sysctl(mib, 3, procargs, &size, NULL, 0) != 0) {
        /*
         * XNU returns EIO when it cannot copy the target's VM map, which
         * happens while a process exits or when its memory is protected.
         * That is a per-process condition: skip it instead of aborting
         * the whole scan, keeping ENOMEM and other errors fatal.
         */
        if (errno == EIO) {
            free(procargs);
            return -1;
        }
        read_result = classify_process_read_error();
        report_process_read_error(read_result, "sysctl(KERN_PROCARGS2)");
        free(procargs);
        return read_result;
    }
    /* Never scan past the bytes sysctl() reported. */
    if (size > payload_size) {
        free(procargs);
        return -1;
    }

    sp = procargs + sizeof(int);
    end = procargs + size;

    while (sp < end && *sp != '\0') {
        sp++;
    }
    while (sp < end && *sp == '\0') {
        sp++;
    }

    if (sp >= end || *sp == '\0') {
        free(procargs);
        return -1;
    }

    /* Require a NUL-terminated argv[0] inside the payload. */
    nul = sp;

    while (nul < end && *nul != '\0') {
        nul++;
    }
    if (nul >= end) {
        free(procargs);
        return -1;
    }
    argv0_len = (size_t)(nul - sp);
    if (argv0_len >= bufsize) {
        /* Truncate a long argv[0] instead of dropping the process. */
        argv0_len = bufsize - 1;
        *truncated = 1;
    }
    memcpy(buf, sp, argv0_len);
    buf[argv0_len] = '\0';

    free(procargs);
    return 0;
}

/**
 * @brief Convert proc_taskallinfo to the portable process structure.
 *
 * @param task_info Source structure.
 * @param proc Destination structure.
 * @param read_cmd Non-zero to read argv[0].
 * @return 0 on success, -1 when the process should be skipped, or
 *         PROCESS_ITER_ERROR for a resource or I/O failure.
 */
static int proc_taskinfo_to_proc(struct proc_taskallinfo *task_info,
                                 struct process *proc, int read_cmd) {
    proc->pid = (pid_t)task_info->pbsd.pbi_pid;
    proc->ppid = (pid_t)task_info->pbsd.pbi_ppid;
    proc->cpu_time =
        platform_time_to_ms((double)task_info->ptinfo.pti_total_user) +
        platform_time_to_ms((double)task_info->ptinfo.pti_total_system);
    if (!read_cmd) {
        return 0;
    }
    return get_proc_argv0(proc->pid, proc->command, sizeof(proc->command),
                          &proc->command_truncated);
}

/**
 * @brief Read detailed task information for one PID.
 *
 * @param pid PID to query.
 * @param task_info Structure to populate.
 * @return 0 on success, -1 when the process must be skipped, or
 *         PROCESS_ITER_ERROR for a resource or I/O failure.
 *
 * @note A positive short proc_pidinfo() read is a process-lifetime race; a
 *       non-positive return with no errno is treated as a hard lookup error.
 */
static int get_proc_taskinfo(pid_t pid, struct proc_taskallinfo *task_info) {
    int info_size, bytes;
    info_size = (int)sizeof(*task_info);
    /* Clear errno: proc_pidinfo() need not set it on a short read. */
    errno = 0;
    bytes = proc_pidinfo(pid, PROC_PIDTASKALLINFO, 0, task_info, info_size);
    if (bytes != info_size) {
        int read_result;
        /* A positive short read is a process that changed or disappeared. */
        if (bytes > 0) {
            return -1;
        }
        /* A non-positive return without errno is a real lookup failure. */
        if (errno == 0) {
            errno = EIO;
        }
        read_result = classify_process_read_error();
        report_process_read_error(read_result, "proc_pidinfo");
        return read_result;
    }
    if (task_info->pbsd.pbi_status == SZOMB) {
        return -1;
    }
    if (task_info->pbsd.pbi_flags & PROC_FLAG_SYSTEM) {
        return -1;
    }
    return 0;
}

/**
 * @brief Read the parent PID of a process.
 *
 * @param pid PID to query.
 * @return The parent PID, or -1 when the process is gone, a zombie, or the
 *         platform lookup fails.
 *
 * @note getppid_of(1) differs: Linux returns -1, FreeBSD 0, macOS 0 or -1.
 */
pid_t getppid_of(pid_t pid) {
    struct proc_taskallinfo *task_info;
    pid_t ppid;
    /* Heap-allocate: proc_taskallinfo exceeds the 256-byte stack limit. */
    task_info = (struct proc_taskallinfo *)malloc(sizeof(*task_info));
    if (task_info == NULL) {
        return (pid_t)(-1);
    }
    ppid = (get_proc_taskinfo(pid, task_info) == 0)
               ? (pid_t)task_info->pbsd.pbi_ppid
               : (pid_t)(-1);
    free(task_info);
    return ppid;
}

/**
 * @brief Read one process's parent for is_child_of_via().
 *
 * @param context Unused.
 * @param pid PID whose parent is wanted.
 * @return The parent PID, or -1 on failure.
 */
static pid_t is_child_lookup(void *context, pid_t pid) {
    (void)context;
    return getppid_of(pid);
}

/**
 * @brief Determine whether one process descends from another.
 *
 * @param child_pid PID to test.
 * @param parent_pid PID of the potential ancestor.
 * @return 1 when parent_pid is in the ancestry chain, 0 otherwise.
 *
 * Walks the shared parent chain with the platform's lookup. Returns 0 for
 * an invalid or self pair, a chain longer than IS_CHILD_MAX_DEPTH, or two
 * consecutive lookup failures.
 */
int is_child_of(pid_t child_pid, pid_t parent_pid) {
    return is_child_of_via(is_child_lookup, NULL, child_pid, parent_pid);
}

/**
 * @brief Read information for one PID into the process structure.
 *
 * @param pid PID to query.
 * @param proc Structure to populate.
 * @param read_cmd Non-zero to read argv[0].
 * @return 0 on success, -1 when the process should be skipped, or
 *         PROCESS_ITER_ERROR when the process table could not be read.
 */
static int read_process_info(pid_t pid, struct process *proc, int read_cmd) {
    struct proc_taskallinfo *task_info;
    int ret;
    memset(proc, 0, sizeof(struct process));
    task_info = (struct proc_taskallinfo *)malloc(sizeof(*task_info));
    if (task_info == NULL) {
        return PROCESS_ITER_ERROR;
    }
    ret = get_proc_taskinfo(pid, task_info);
    if (ret != 0) {
        free(task_info);
        return ret;
    }
    ret = proc_taskinfo_to_proc(task_info, proc, read_cmd);
    if (ret == 0) {
        /* pbi_start_tvusec is microseconds; only equality matters. */
        proc->start_time = (double)task_info->pbsd.pbi_start_tvsec +
                           (double)task_info->pbsd.pbi_start_tvusec / 1e6;
    }
    free(task_info);
    return ret;
}

/**
 * @brief Retrieve the next process matching the filter.
 *
 * @param iter Iterator to advance.
 * @param proc Structure to populate.
 * @return 0 with data in proc, -1 when the scan ends or an argument is
 *         NULL; all backends return PROCESS_ITER_ERROR when a scan stops
 *         early on a hard read error.
 *
 * Always populates pid, ppid, cpu_time and start_time; command is filled
 * only when filter->read_cmd is set. Zombies and system processes are
 * skipped where the platform can identify them.
 */
int get_next_process(struct process_iterator *iter, struct process *proc) {
    if (iter == NULL || proc == NULL || iter->filter == NULL) {
        return -1;
    }
    if (iter->current_index >= iter->proc_count) {
        return -1;
    }
    if (iter->filter->pid != 0 && !iter->filter->include_children) {
        int read_result;
        read_result =
            read_process_info(iter->filter->pid, proc, iter->filter->read_cmd);
        iter->current_index = iter->proc_count = 0;
        if (read_result == PROCESS_ITER_ERROR) {
            return PROCESS_ITER_ERROR;
        }
        clear_process_read_error_streak();
        if (read_result != 0) {
            return -1;
        }
        iter->current_index = iter->proc_count = 1;
        return 0;
    }
    while (iter->current_index < iter->proc_count) {
        int read_result;
        pid_t pid = iter->pid_list[iter->current_index++];
        /* Filter before reading: argv[0] lookup is the costly part. */
        if (!process_matches_filter(pid, iter->filter)) {
            continue;
        }
        read_result = read_process_info(pid, proc, iter->filter->read_cmd);
        if (read_result == PROCESS_ITER_ERROR) {
            iter->current_index = iter->proc_count;
            return PROCESS_ITER_ERROR;
        }
        if (read_result == 0) {
            clear_process_read_error_streak();
            return 0;
        }
    }
    clear_process_read_error_streak();
    return -1;
}

/**
 * @brief Release the iterator's platform-specific resources.
 *
 * @param iter Iterator to close.
 * @return 0 on success, -1 on a close failure; macOS has none to fail.
 *
 * @note Re-initialize the iterator before using it again.
 */
int close_process_iterator(struct process_iterator *iter) {
    if (iter == NULL) {
        return -1;
    }
    free(iter->pid_list);
    memset(iter, 0, sizeof(*iter));
    return 0;
}

#endif
#else
/* Keep the translation unit non-empty on other platforms. */
typedef int cpulimit_process_iterator_apple_placeholder;
#endif
