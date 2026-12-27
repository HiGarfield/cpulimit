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

#include "stopped_pids.h"

#include "list.h"
#include "process_iterator.h"
#include "util.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * @brief Undo a suspension that could not be recorded.
 *
 * @param pid PID that received SIGSTOP.
 * @param start_time Start time of the suspended process, or
 *        UNKNOWN_START_TIME.
 * @return RECORD_STOPPED_RESUMED or RECORD_STOPPED_STILL_STOPPED.
 *
 * @note PID 1 is dropped without a signal instead.
 */
static int undo_unrecorded_suspension(pid_t pid, double start_time) {
    /* Never signal PID 1 or a non-positive PID, even to undo a suspension. */
    if (pid <= 1) {
        return RECORD_STOPPED_RESUMED;
    }
    if (!start_time_matches(start_time, UNKNOWN_START_TIME)) {
        double current;
        current = get_process_start_time(pid);
        /* A different known owner means the suspended process is gone. */
        if (!start_time_matches(current, UNKNOWN_START_TIME) &&
            !start_time_matches(current, start_time)) {
            return RECORD_STOPPED_RESUMED;
        }
    }
    if (kill(pid, SIGCONT) != 0 && errno != ESRCH) {
        return RECORD_STOPPED_STILL_STOPPED;
    }
    return RECORD_STOPPED_RESUMED;
}

int stopped_pids_record(struct list *stopped_pids, pid_t pid,
                        double start_time) {
    struct stopped_pid_record *rec;
    struct list_node *node;

    if (stopped_pids == NULL) {
        return undo_unrecorded_suspension(pid, start_time);
    }

    for (node = first_list_node(stopped_pids); node != NULL;
         node = node->next) {
        rec = (struct stopped_pid_record *)node->data;
        if (rec != NULL && rec->pid == pid) {
            /* An unreadable update cannot invalidate a known identity. */
            if (!start_time_matches(start_time, UNKNOWN_START_TIME) ||
                start_time_matches(rec->start_time, UNKNOWN_START_TIME)) {
                rec->start_time = start_time;
            }
            return 0;
        }
    }
    rec = (struct stopped_pid_record *)malloc(sizeof(*rec));
    if (rec != NULL) {
        rec->pid = pid;
        rec->start_time = start_time;
        if (add_list_elem(stopped_pids, rec) != NULL) {
            return 0;
        }
        free(rec);
    }
    /* Undo an unrecordable suspension at once so the member is not stranded. */
    return undo_unrecorded_suspension(pid, start_time);
}

int stopped_pids_resume_departed(struct list *stopped_pids,
                                 const struct list *active_members,
                                 int verbose) {
    struct list_node *node, *next_node;
    int failed = 0;

    set_verbose_diagnostics(verbose);
    if (stopped_pids == NULL) {
        return 0;
    }
    for (node = first_list_node(stopped_pids); node != NULL; node = next_node) {
        const struct stopped_pid_record *rec =
            (const struct stopped_pid_record *)node->data;
        pid_t pid;
        int keep_record = 0;
        next_node = node->next;
        if (rec == NULL) {
            destroy_list_node(stopped_pids, node);
            continue;
        }
        pid = rec->pid;
        /* Never signal PID 1 or a non-positive PID, even on a resume. */
        if (pid <= 1) {
            destroy_list_node(stopped_pids, node);
            continue;
        }
        /* Current members are resumed by the regular SIGCONT round. */
        if (find_process_in_list_by_pid(active_members, pid) == NULL) {
            int resumed = 1;
            /* Recheck the start time so a recycled PID is not resumed. */
            if (!start_time_matches(rec->start_time, UNKNOWN_START_TIME)) {
                double current = get_process_start_time(pid);
                /* A changed start time proves the PID owner was replaced. */
                if (!start_time_matches(current, UNKNOWN_START_TIME) &&
                    !start_time_matches(current, rec->start_time)) {
                    resumed = 0;
                }
            }
            /* Keep the record on a non-ESRCH failure for a later retry. */
            if (resumed && kill(pid, SIGCONT) != 0) {
                int err = errno;
                if (verbose && err != ESRCH) {
                    fprintf(
                        stderr,
                        "Warning: cannot resume PID %ld with SIGCONT: %s\n         It may remain stopped; run 'kill -CONT %ld' to recover.\n",
                        (long)pid, strerror(err), (long)pid);
                }
                if (err != ESRCH) {
                    failed++;
                    keep_record = 1;
                }
            }
        } else {
            /* The regular round owns this record until its SIGCONT succeeds. */
            keep_record = 1;
        }
        if (!keep_record) {
            destroy_list_node(stopped_pids, node);
        }
    }
    return failed;
}

void stopped_pids_forget(struct list *stopped_pids, pid_t pid) {
    struct list_node *node, *next_node;

    if (stopped_pids == NULL) {
        return;
    }
    for (node = first_list_node(stopped_pids); node != NULL; node = next_node) {
        const struct stopped_pid_record *rec =
            (const struct stopped_pid_record *)node->data;
        next_node = node->next;
        if (rec == NULL || rec->pid != pid) {
            continue;
        }
        free(node->data);
        delete_list_node(stopped_pids, node);
    }
}

const struct stopped_pid_record *
stopped_pids_find(const struct list *stopped_pids, pid_t pid) {
    const struct list_node *node;

    if (stopped_pids == NULL) {
        return NULL;
    }
    for (node = first_list_node(stopped_pids); node != NULL;
         node = node->next) {
        const struct stopped_pid_record *rec =
            (const struct stopped_pid_record *)node->data;
        if (rec != NULL && rec->pid == pid) {
            return rec;
        }
    }
    return NULL;
}
