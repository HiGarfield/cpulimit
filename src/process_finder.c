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

/**
 * @brief Print one finder diagnostic in verbose mode.
 *
 * @param message Diagnostic line to print.
 *
 * @note A failed lookup is a handled condition whose caller decides whether
 *       the run ends; non-verbose runs stay silent and verbose runs report
 *       every occurrence.
 */
static void report_finder_diagnostic(const char *message) {
    if (verbose_diagnostics_enabled()) {
        fprintf(stderr, "%s\n", message);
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
    /* An empty basename can never name an executable, absolute or not. */
    if (get_file_basename(process_name)[0] == '\0') {
        return 0;
    }
    full_path_cmp = process_name[0] == '/';
    cmp_name = full_path_cmp ? process_name : get_file_basename(process_name);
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
    int close_rc;

    if (process_name == NULL || process_name[0] == '\0') {
        return -1;
    }
    if (get_file_basename(process_name)[0] == '\0') {
        return 0;
    }
    proc = (struct process *)malloc(sizeof(*proc));
    if (proc == NULL) {
        report_finder_diagnostic("Memory allocation failed for the process");
        return -1;
    }
    filter.pid = 0;
    filter.include_children = 0;
    filter.read_cmd = 1;
    if (init_process_iterator(&iter, &filter) != 0) {
        report_finder_diagnostic("Failed to initialize process iterator");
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
    close_rc = close_process_iterator(&iter);
    if (close_rc != 0) {
        report_finder_diagnostic("Failed to close process iterator");
    }
    if (scan_rc == PROCESS_ITER_ERROR) {
        report_finder_diagnostic("Failed to read process name for init check");
        return -1;
    }
    if (close_rc != 0) {
        return -1;
    }
    return found;
}

/**
 * @brief Extract the PID from a PID or signed probe result.
 *
 * @param entry Positive PID or negative inaccessible-probe result.
 * @return The PID magnitude.
 */
static pid_t candidate_pid(pid_t entry) {
    return entry < 0 ? -entry : entry;
}

/**
 * @brief Tell whether no other candidate is an ancestor of this one.
 *
 * @param candidates Every PID that matched the name, or the signed probe
 *        result of each match (zero marks a vanished candidate and is
 *        ignored).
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
            if (candidates[i] != 0 && parent != pid &&
                candidate_pid(candidates[i]) == parent) {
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
 *       known. A failed close is reported only in verbose mode and does not
 *       discard a completed scan.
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
    if (get_file_basename(process_name)[0] == '\0') {
        return 0;
    }

    full_path_cmp = process_name[0] == '/';
    process_cmp_name =
        full_path_cmp ? process_name : get_file_basename(process_name);
    proc = (struct process *)malloc(sizeof(struct process));
    if (proc == NULL) {
        report_finder_diagnostic("Memory allocation failed for the process");
        return 0;
    }

    filter.pid = 0;
    filter.include_children = 0;
    filter.read_cmd = 1;
    if (init_process_iterator(&iter, &filter) != 0) {
        report_finder_diagnostic("Failed to initialize process iterator");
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
                    if (verbose_diagnostics_enabled()) {
                        fprintf(stderr, "Too many processes named '%s'\n",
                                process_cmp_name);
                    }
                    free(candidates);
                    free(proc);
                    if (close_process_iterator(&iter) != 0) {
                        report_finder_diagnostic(
                            "Failed to close process iterator");
                    }
                    return 0;
                }
                grown = (pid_t *)realloc(candidates, new_cap * sizeof(*grown));
                if (grown == NULL) {
                    report_finder_diagnostic(
                        "Memory allocation failed for the candidates");
                    free(candidates);
                    free(proc);
                    if (close_process_iterator(&iter) != 0) {
                        report_finder_diagnostic(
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
        report_finder_diagnostic("Failed to close process iterator");
    }
    /* Discard a partial scan: candidates holds only a prefix of the table. */
    if (scan_rc == PROCESS_ITER_ERROR) {
        report_finder_diagnostic("Failed to read process name");
        free(candidates);
        return 0;
    }

    /* Re-probe every match; a vanished one falls back. */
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
    /*
     * Replace each slot with its signed probe result. Ranking then sees
     * only live matches (a zero slot vanished), so a vanished ancestor no
     * longer hides its surviving descendants from the topmost check.
     */
    for (i = 0; i < n_candidates; i++) {
        if (candidates[i] == pid) {
            candidates[i] = probe;
        } else {
            candidates[i] = find_process_by_pid(candidates[i]);
        }
    }
    best_pid = 0;
    best_probe = 0;
    best_topmost = 0;
    for (i = 0; i < n_candidates; i++) {
        pid_t candidate_probe = candidates[i];
        pid_t candidate;
        int better, topmost;
        if (candidate_probe == 0) {
            continue;
        }
        candidate = candidate_pid(candidate_probe);
        topmost = candidate_is_topmost(candidates, n_candidates, candidate);
        if (best_pid == 0) {
            best_pid = candidate;
            best_probe = candidate_probe;
            best_topmost = topmost;
            continue;
        }
        /* Use the same keys as the scan so the fallback agrees with it. */
        if ((candidate_probe > 0) != (best_probe > 0)) {
            better = candidate_probe > 0;
        } else if (topmost != best_topmost) {
            better = topmost;
        } else {
            better = candidate < best_pid;
        }
        if (better) {
            best_pid = candidate;
            best_probe = candidate_probe;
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
 * @param start_time Optional output for the identity read with the name.
 * @return 1 when a different executable is confirmed, 0 when a completed
 *         scan confirms the expected one, -1 when the answer is unknown.
 *
 * @note A failed scan, setup or close must not be read as "same name" or
 *       as a confirmed different name: the PID may have been recycled and
 *       must not be limited on that guess.
 */
int process_has_other_name(pid_t pid, const char *process_name,
                           double *start_time) {
    struct process_iterator iter;
    struct process_filter filter;
    struct process *proc;
    int other_name = 0;
    int scan_rc;
    int close_rc;

    if (start_time != NULL) {
        *start_time = UNKNOWN_START_TIME;
    }
    if (pid <= 1 || process_name == NULL || process_name[0] == '\0' ||
        get_file_basename(process_name)[0] == '\0') {
        return -1;
    }
    proc = (struct process *)malloc(sizeof(struct process));
    if (proc == NULL) {
        report_finder_diagnostic("Memory allocation failed for the process");
        return -1;
    }
    /* A single-PID filter reads just one process entry. */
    filter.pid = pid;
    filter.include_children = 0;
    filter.read_cmd = 1;
    if (init_process_iterator(&iter, &filter) != 0) {
        report_finder_diagnostic("Failed to initialize process iterator");
        free(proc);
        return -1;
    }
    scan_rc = get_next_process(&iter, proc);
    if (scan_rc == 0) {
        if (proc->pid != pid) {
            /* An entry for another PID cannot identify this one. */
            other_name = -1;
        } else {
            if (start_time != NULL) {
                *start_time = start_time_is_known(proc->start_time)
                                  ? proc->start_time
                                  : UNKNOWN_START_TIME;
            }
            if (proc->command_truncated) {
                /* A truncated argv[0] cannot confirm either outcome. */
                other_name = -1;
            } else if (!process_name_matches_cmd(process_name, proc->command,
                                                 proc->command_truncated)) {
                other_name = 1;
            }
        }
    }
    free(proc);
    close_rc = close_process_iterator(&iter);
    if (close_rc != 0) {
        report_finder_diagnostic("Failed to close process iterator");
    }
    if (scan_rc == PROCESS_ITER_ERROR) {
        report_finder_diagnostic(
            "Failed to read process name for verification");
        return -1;
    }
    /* No matching entry means the PID vanished: the name is unverified. */
    if (scan_rc != 0) {
        return -1;
    }
    if (close_rc != 0) {
        if (start_time != NULL) {
            *start_time = UNKNOWN_START_TIME;
        }
        return -1;
    }
    return other_name;
}
