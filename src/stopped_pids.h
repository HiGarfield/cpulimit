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

#ifndef CPULIMIT_STOPPED_PIDS_H
#define CPULIMIT_STOPPED_PIDS_H

#ifdef __cplusplus
extern "C" {
#endif

#include <sys/types.h>

struct list;

/**
 * @struct stopped_pid_record
 * @brief A suspension this process group delivered and still owes SIGCONT.
 */
struct stopped_pid_record {
    /**
     * @brief PID that received SIGSTOP.
     */
    pid_t pid;

    /**
     * @brief Process start time when suspended, or UNKNOWN_START_TIME.
     */
    double start_time;

    /**
     * @brief Non-zero once a failed deferred resume was reported for it.
     */
    int warned;
};

/**
 * @def RECORD_STOPPED_RESUMED
 * @brief stopped_pids_record(): the suspension was undone.
 */
#define RECORD_STOPPED_RESUMED (-1)

/**
 * @def RECORD_STOPPED_STILL_STOPPED
 * @brief stopped_pids_record(): neither a record nor an undo was possible.
 */
#define RECORD_STOPPED_STILL_STOPPED (-2)

/**
 * @brief Record a member that was just suspended with SIGSTOP.
 *
 * @param stopped_pids Owning list of stopped_pid_record pointers, or NULL.
 * @param pid PID that was suspended.
 * @param start_time Start time at suspension, or UNKNOWN_START_TIME.
 * @return 0 when recorded, RECORD_STOPPED_RESUMED when the suspension was
 *         undone, RECORD_STOPPED_STILL_STOPPED when neither was possible.
 *
 * @note A NULL list makes the suspension unrecordable, so it is undone at
 *       once.
 */
int stopped_pids_record(struct list *stopped_pids, pid_t pid,
                        double start_time);

/**
 * @brief Resume recorded PIDs that have left the group.
 *
 * @param stopped_pids Owning list of stopped_pid_record pointers, or NULL.
 * @param active_members List of struct process members still in the group,
 *        or NULL when the group has no active list.
 * @param verbose Non-zero to name each PID that could not be resumed.
 * @return Number of PIDs that may still be stopped, ignoring ESRCH.
 *
 * @note Current members are resumed by the regular SIGCONT round. A failed
 *       delivery keeps its record for a later retry. PID 1 records are
 *       dropped without a signal.
 */
int stopped_pids_resume_departed(struct list *stopped_pids,
                                 const struct list *active_members,
                                 int verbose);

/**
 * @brief Drop a suspension record without resuming the PID.
 *
 * @param stopped_pids Owning list of stopped_pid_record pointers, or NULL.
 * @param pid PID to forget.
 *
 * @note Used after a failed signal: the PID may have been recycled, so a
 *       later resume could reach an unrelated process.
 */
void stopped_pids_forget(struct list *stopped_pids, pid_t pid);

/**
 * @brief Find the suspension record for one PID.
 *
 * @param stopped_pids Owning list of stopped_pid_record pointers, or NULL.
 * @param pid PID to find.
 * @return The record, or NULL when none exists.
 */
const struct stopped_pid_record *
stopped_pids_find(const struct list *stopped_pids, pid_t pid);

#ifdef __cplusplus
}
#endif

#endif
