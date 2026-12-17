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

#include "process_finder.h"

#include "path_util.h"
#include "process_iterator.h"
#include "util.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FINDER_DIAGNOSTIC_KEY_SIZE 256

/* Each lookup keeps its own streak so a clean lookup cannot clear another. */
#define FINDER_DIAGNOSTIC_SLOT_FIND 0
#define FINDER_DIAGNOSTIC_SLOT_VERIFY 1
#define FINDER_DIAGNOSTIC_SLOT_INIT_NAME 2
#define FINDER_DIAGNOSTIC_SLOT_SIZE 64

static char find_diagnostic[FINDER_DIAGNOSTIC_SLOT_SIZE];
static char verify_diagnostic[FINDER_DIAGNOSTIC_SLOT_SIZE];
static char init_name_diagnostic[FINDER_DIAGNOSTIC_SLOT_SIZE];

/**
 * @brief Return the diagnostic streak storage for one lookup.
 *
 * @param slot FINDER_DIAGNOSTIC_SLOT_* selector.
 * @return The slot buffer, or NULL for an invalid selector.
 */
static char *finder_diagnostic_slot(int slot) {
    switch (slot) {
    case FINDER_DIAGNOSTIC_SLOT_FIND:
        return find_diagnostic;
    case FINDER_DIAGNOSTIC_SLOT_VERIFY:
        return verify_diagnostic;
    case FINDER_DIAGNOSTIC_SLOT_INIT_NAME:
        return init_name_diagnostic;
    default:
        return NULL;
    }
}

/**
 * @brief Print one diagnostic per consecutive streak of the same key.
 *
 * @param slot Lookup whose streak is being reported.
 * @param key Streak identity, usually the message itself.
 * @param message Diagnostic to print when the streak is clear.
 *
 * @note One report per message stops one failure kind from hiding another.
 *       Slots are independent so a completed scan from another lookup cannot
 *       clear a streak whose failure is still recurring.
 */
static void report_finder_diagnostic_key(int slot, const char *key,
                                         const char *message) {
    char *last = finder_diagnostic_slot(slot);

    if (last == NULL || key == NULL || key[0] == '\0' || message == NULL) {
        return;
    }
    if (strcmp(key, last) == 0) {
        return;
    }
    fprintf(stderr, "%s\n", message);
    (void)snprintf(last, FINDER_DIAGNOSTIC_SLOT_SIZE, "%s", key);
}

/**
 * @brief Print one process-finder diagnostic per consecutive streak.
 *
 * @param slot Lookup whose streak is being reported.
 * @param message Diagnostic to print when its streak is clear.
 *
 * @note The streak is keyed by message, so a different failure is reported
 *       even while another kind keeps recurring.
 */
static void report_finder_diagnostic(int slot, const char *message) {
    report_finder_diagnostic_key(slot, message, message);
}

/**
 * @brief End one lookup's diagnostic streak after a completed scan.
 *
 * @param slot Lookup whose condition has cleared.
 */
static void clear_finder_diagnostic_streak(int slot) {
    char *last = finder_diagnostic_slot(slot);

    if (last != NULL) {
        last[0] = '\0';
    }
}

/**
 * @def PROC_FINDER_INITIAL_CANDIDATES
 * @brief Initial candidate capacity; the list grows on demand.
 */
#define PROC_FINDER_INITIAL_CANDIDATES 8

/**
 * @brief Check whether a process exists and can be controlled.
 *
 * @param pid PID to probe.
 * @return pid when kill(pid, 0) succeeds, -pid on EPERM or EACCES, 0 when
 *         the PID is invalid, absent or PID 1.
 */
pid_t find_process_by_pid(pid_t pid) {
    /* Reject non-positive PIDs and PID 1 before any kill() call. */
    /* No signal, including the kill(pid, 0) probe, may reach init. */
    if (pid <= 0 || pid == 1) {
        return 0;
    }
    if (kill(pid, 0) == 0) {
        return pid;
    }
    /* EACCES and EPERM both mean the process exists but is out of reach. */
    if (errno == EPERM || errno == EACCES) {
        return -pid;
    }
    return 0;
}

/**
 * @brief Compare a target name against one process's argv[0].
 *
 * @param process_name Name or absolute path as typed by the operator.
 * @param command argv[0] as reported by the OS.
 * @param command_truncated Non-zero when command is a truncated argv[0].
 * @return 1 when the two name the same executable, 0 otherwise.
 *
 * An absolute argument is compared in full; any other name by basename.
 * A truncated command never matches: its tail, and therefore its basename,
 * is no longer available. Shared by the finder, the PID-reuse check and
 * cli.c's init-name check so all three agree on what counts as a match.
 */
int process_name_matches_cmd(const char *process_name, const char *command,
                             int command_truncated) {
    const char *cmp_name;
    const char *cmd_cmp_name;
    int full_path_cmp;

    if (process_name == NULL || command == NULL || process_name[0] == '\0') {
        return 0;
    }
    if (command_truncated) {
        return 0;
    }
    full_path_cmp = process_name[0] == '/';
    cmp_name = full_path_cmp ? process_name : get_file_basename(process_name);
    /* An empty comparison name would match every argv[0] ending in '/'. */
    if (cmp_name[0] == '\0') {
        return 0;
    }
    cmd_cmp_name = full_path_cmp ? command : get_file_basename(command);
    return strcmp(cmd_cmp_name, cmp_name) == 0;
}

/**
 * @brief Check whether any process other than PID 1 carries this name.
 *
 * @param process_name Name or absolute path as typed by the operator.
 * @return 1 when a non-init match exists, 0 when a clean, completed scan
 *         proves none does, -1 when the answer cannot be established.
 *
 * @note Only a completed scan closed cleanly may answer 0, because cli.c
 *       refuses the name on that value.
 */
int process_name_has_non_init_match(const char *process_name) {
    struct process_iterator iter;
    struct process_filter filter;
    struct process *proc;
    int found = 0;
    int scan_rc = 0;

    if (process_name == NULL || process_name[0] == '\0') {
        return -1;
    }
    proc = (struct process *)malloc(sizeof(*proc));
    if (proc == NULL) {
        return -1;
    }
    filter.pid = 0;
    filter.include_children = 0;
    filter.read_cmd = 1;
    if (init_process_iterator(&iter, &filter) != 0) {
        free(proc);
        return -1;
    }
    while (found == 0 && (scan_rc = get_next_process(&iter, proc)) == 0) {
        if (proc->pid > 1 &&
            process_name_matches_cmd(process_name, proc->command,
                                     proc->command_truncated)) {
            found = 1;
        }
    }
    free(proc);
    /* A failed close is not a completed scan. */
    if (close_process_iterator(&iter) != 0) {
        report_finder_diagnostic(FINDER_DIAGNOSTIC_SLOT_INIT_NAME,
                                 "Failed to close process iterator");
        return -1;
    }
    clear_finder_diagnostic_streak(FINDER_DIAGNOSTIC_SLOT_INIT_NAME);
    if (scan_rc == PROCESS_ITER_ERROR) {
        return -1;
    }
    return found;
}

/**
 * @brief Tell whether no other candidate is an ancestor of this one.
 *
 * @param candidates Every PID that matched the name.
 * @param count Number of candidates.
 * @param pid The candidate to test.
 * @return Non-zero when pid is the topmost of its family.
 */
static int candidate_is_topmost(const pid_t *candidates, size_t count,
                                pid_t pid) {
    unsigned depth = 0;
    pid_t current = pid;
    while (current > 1 && depth < IS_CHILD_MAX_DEPTH) {
        pid_t parent = getppid_of(current);
        size_t i;
        /* Retry a transient negative getppid_of() result; zero ends the walk.
         */
        if (parent < 0) {
            parent = getppid_of(current);
        }
        if (parent <= 0 || parent == current) {
            break;
        }
        for (i = 0; i < count; i++) {
            if (candidates[i] == parent && candidates[i] != pid) {
                return 0;
            }
        }
        current = parent;
        depth++;
    }
    return 1;
}

/**
 * @brief Pick the preferred match out of every process sharing a name.
 *
 * @param candidates Matching PIDs.
 * @param count Number of candidates.
 * @return The preferred PID, or 0 when count is 0.
 *
 * A topmost candidate is preferred over a descendant, then the smallest PID
 * wins. Both keys depend on one candidate alone, so the result does not
 * depend on the platform's scan order.
 */
static pid_t select_preferred_candidate(const pid_t *candidates, size_t count) {
    size_t i;
    pid_t best = 0;
    int best_topmost = 0;
    for (i = 0; i < count; i++) {
        int topmost = candidate_is_topmost(candidates, count, candidates[i]);
        if (best == 0 || (topmost && !best_topmost) ||
            (topmost == best_topmost && candidates[i] < best)) {
            best = candidates[i];
            best_topmost = topmost;
        }
    }
    return best;
}

/**
 * @brief Find a running process by executable name or path.
 *
 * @param process_name Name or absolute path of the executable.
 * @return Positive PID when found and accessible, negative -PID when
 *         permission is denied, 0 when not found or on a failed scan.
 *
 * Compares against argv[0], in full for an absolute argument and otherwise
 * by basename. Among matches the topmost ancestor wins, then the smallest
 * PID; a controllable match is preferred and a vanished winner falls back.
 *
 * @note Scans every process; prefer find_process_by_pid() when the PID is
 *       known. A failed close is reported but does not discard the result.
 */
pid_t find_process_by_name(const char *process_name) {
    pid_t pid = 0;
    pid_t probe, best_pid, best_probe;
    int best_topmost;
    /* Keep every match: the list grows so no candidate is silently dropped. */
    pid_t *candidates = NULL;
    size_t n_candidates = 0;
    size_t candidates_cap = 0;
    size_t i;
    int scan_rc = 0;
    int close_rc;
    struct process_iterator iter;
    struct process_filter filter;
    struct process *proc;
    int full_path_cmp;
    const char *process_cmp_name;

    if (process_name == NULL || process_name[0] == '\0') {
        return 0;
    }

    full_path_cmp = process_name[0] == '/';
    process_cmp_name =
        full_path_cmp ? process_name : get_file_basename(process_name);
    if (process_cmp_name[0] == '\0') {
        return 0;
    }
    proc = (struct process *)malloc(sizeof(struct process));
    if (proc == NULL) {
        report_finder_diagnostic(FINDER_DIAGNOSTIC_SLOT_FIND,
                                 "Memory allocation failed for the process");
        return 0;
    }

    filter.pid = 0;
    filter.include_children = 0;
    filter.read_cmd = 1;
    if (init_process_iterator(&iter, &filter) != 0) {
        report_finder_diagnostic(FINDER_DIAGNOSTIC_SLOT_FIND,
                                 "Failed to initialize process iterator");
        free(proc);
        return 0;
    }

    while ((scan_rc = get_next_process(&iter, proc)) == 0) {
        /* Never select PID 1 or an invalid non-positive PID by name. */
        if (proc->pid <= 1) {
            continue;
        }
        if (process_name_matches_cmd(process_name, proc->command,
                                     proc->command_truncated)) {
            /* Grow the list: a dropped match cannot be a fallback. */
            if (n_candidates == candidates_cap) {
                size_t size_max = 0;
                size_t new_cap;
                pid_t *grown;
                /* Use unsigned wraparound for SIZE_MAX, not a signed cast. */
                size_max--;
                new_cap = candidates_cap != 0 ? candidates_cap * 2
                                              : PROC_FINDER_INITIAL_CANDIDATES;
                /* Doubling wrapped or the byte count overflows. */
                if (new_cap < candidates_cap ||
                    new_cap > size_max / sizeof(*candidates)) {
                    static char too_many_message[FINDER_DIAGNOSTIC_KEY_SIZE];
                    (void)snprintf(too_many_message, sizeof(too_many_message),
                                   "Too many processes named '%s'",
                                   process_cmp_name);
                    report_finder_diagnostic_key(FINDER_DIAGNOSTIC_SLOT_FIND,
                                                 "Too many processes named",
                                                 too_many_message);
                    free(candidates);
                    free(proc);
                    if (close_process_iterator(&iter) != 0) {
                        report_finder_diagnostic(
                            FINDER_DIAGNOSTIC_SLOT_FIND,
                            "Failed to close process iterator");
                    }
                    return 0;
                }
                grown = (pid_t *)realloc(candidates, new_cap * sizeof(*grown));
                if (grown == NULL) {
                    report_finder_diagnostic(
                        FINDER_DIAGNOSTIC_SLOT_FIND,
                        "Memory allocation failed for the candidates");
                    free(candidates);
                    free(proc);
                    if (close_process_iterator(&iter) != 0) {
                        report_finder_diagnostic(
                            FINDER_DIAGNOSTIC_SLOT_FIND,
                            "Failed to close process iterator");
                    }
                    return 0;
                }
                candidates = grown;
                candidates_cap = new_cap;
            }
            candidates[n_candidates++] = proc->pid;
        }
    }
    free(proc);
    /* A failed close is reported but does not discard a completed scan. */
    close_rc = close_process_iterator(&iter);
    if (close_rc != 0) {
        report_finder_diagnostic(FINDER_DIAGNOSTIC_SLOT_FIND,
                                 "Failed to close process iterator");
    } else {
        clear_finder_diagnostic_streak(FINDER_DIAGNOSTIC_SLOT_FIND);
    }
    /* Discard a partial scan: candidates holds only a prefix of the table. */
    if (scan_rc == PROCESS_ITER_ERROR) {
        free(candidates);
        return 0;
    }

    /* Re-probe the winner; a vanished one falls back. */
    /* Rank survivors by controllability, then ancestry, then PID. */
    if (n_candidates == 0) {
        free(candidates);
        return 0;
    }
    pid = select_preferred_candidate(candidates, n_candidates);
    probe = find_process_by_pid(pid);
    if (probe > 0) {
        free(candidates);
        return probe;
    }
    best_pid = 0;
    best_probe = 0;
    best_topmost = 0;
    if (probe < 0) {
        best_pid = pid;
        best_probe = probe;
        best_topmost = candidate_is_topmost(candidates, n_candidates, pid);
    }
    for (i = 0; i < n_candidates; i++) {
        pid_t candidate = candidates[i];
        int better, topmost;
        if (candidate == pid) {
            continue;
        }
        probe = find_process_by_pid(candidate);
        if (probe == 0) {
            continue;
        }
        topmost = candidate_is_topmost(candidates, n_candidates, candidate);
        if (best_pid == 0) {
            best_pid = candidate;
            best_probe = probe;
            best_topmost = topmost;
            continue;
        }
        /* Use the same keys as the scan so the fallback agrees with it. */
        if ((probe > 0) != (best_probe > 0)) {
            better = probe > 0;
        } else if (topmost != best_topmost) {
            better = topmost;
        } else {
            better = candidate < best_pid;
        }
        if (better) {
            best_pid = candidate;
            best_probe = probe;
            best_topmost = topmost;
        }
    }
    free(candidates);
    return best_probe;
}

/**
 * @brief Check whether a PID now runs a different executable.
 *
 * @param pid PID to inspect.
 * @param process_name Expected executable name or path.
 * @return 1 when a different executable is confirmed, 0 when a completed
 *         scan confirms the expected one, -1 when the answer is unknown.
 *
 * @note A failed scan, setup or close must not be read as "same name": the
 *       PID may have been recycled and must not be limited on that guess.
 */
int process_has_other_name(pid_t pid, const char *process_name) {
    struct process_iterator iter;
    struct process_filter filter;
    struct process *proc;
    const char *process_cmp_name;
    int full_path_cmp;
    int other_name = 0;
    int scan_rc;
    int close_rc;

    if (pid <= 0 || process_name == NULL || process_name[0] == '\0') {
        return -1;
    }
    full_path_cmp = process_name[0] == '/';
    process_cmp_name =
        full_path_cmp ? process_name : get_file_basename(process_name);
    if (process_cmp_name[0] == '\0') {
        return -1;
    }
    proc = (struct process *)malloc(sizeof(struct process));
    if (proc == NULL) {
        report_finder_diagnostic(FINDER_DIAGNOSTIC_SLOT_VERIFY,
                                 "Memory allocation failed for the process");
        return -1;
    }
    /* A single-PID filter reads just one process entry. */
    filter.pid = pid;
    filter.include_children = 0;
    filter.read_cmd = 1;
    if (init_process_iterator(&iter, &filter) != 0) {
        report_finder_diagnostic(FINDER_DIAGNOSTIC_SLOT_VERIFY,
                                 "Failed to initialize process iterator");
        free(proc);
        return -1;
    }
    scan_rc = get_next_process(&iter, proc);
    if (scan_rc == 0 && !process_name_matches_cmd(process_name, proc->command,
                                                  proc->command_truncated)) {
        other_name = 1;
    }
    free(proc);
    close_rc = close_process_iterator(&iter);
    if (close_rc != 0) {
        report_finder_diagnostic(FINDER_DIAGNOSTIC_SLOT_VERIFY,
                                 "Failed to close process iterator");
    }
    if (scan_rc == PROCESS_ITER_ERROR) {
        report_finder_diagnostic(
            FINDER_DIAGNOSTIC_SLOT_VERIFY,
            "Failed to read process name for verification");
        return -1;
    }
    /* No matching entry means the PID vanished: the name is unverified. */
    if (scan_rc != 0) {
        if (close_rc == 0) {
            clear_finder_diagnostic_streak(FINDER_DIAGNOSTIC_SLOT_VERIFY);
        }
        return -1;
    }
    if (close_rc != 0) {
        return other_name ? 1 : -1;
    }
    clear_finder_diagnostic_streak(FINDER_DIAGNOSTIC_SLOT_VERIFY);
    return other_name;
}
