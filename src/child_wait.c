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

#include "child_wait.h"

#include "cli.h"
#include "signal_forward.h"
#include "signal_handler.h"
#include "time_util.h"
#include "util.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>

/**
 * @def CHILD_KILL_TIMEOUT_MS
 * @brief Grace period in milliseconds before SIGKILL escalation.
 */
#define CHILD_KILL_TIMEOUT_MS 5000

/**
 * @brief Recover the command child after a clock failure.
 *
 * @param child_pid PID of the command child.
 * @param verbose Non-zero for verbose status output.
 *
 * @note The caller can no longer drive the grace timer that the failed clock
 *       was supposed to provide, so resume, escalate and reap the direct
 *       child here. SIGKILL bounds the wait even when the child ignores
 *       softer signals.
 */
static void recover_child_on_clock_error(pid_t child_pid, int verbose) {
    pid_t waited;
    /* Never signal or reap PID 1 or an invalid PID. */
    if (child_pid <= 1) {
        return;
    }
    kill(child_pid, SIGCONT);
    if (signal_command(child_pid, SIGKILL, verbose) != 0) {
        fprintf(stderr, "Error: cannot kill child PID %ld\n", (long)child_pid);
        return;
    }
    do {
        waited = waitpid(child_pid, NULL, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited < 0 && errno != ECHILD) {
        perror("waitpid");
    }
}

/**
 * @def CHILD_POLL_INTERVAL_NS
 * @brief Nanoseconds between waitpid() polls during child cleanup.
 */
#define CHILD_POLL_INTERVAL_NS 50000000L

/**
 * @brief Wait for the child to exit and collect its exit status.
 *
 * @param child_pid PID of the child to wait for.
 * @param cfg Configuration, used for verbose output.
 * @param signal_forwarded Non-zero if the caller already forwarded the quit
 *        signal to the child's process group.
 * @return The child's exit status if reaped, EXIT_FAILURE otherwise.
 *
 * Polls with WNOHANG and WUNTRACED and maps death by signal to 128 + signal.
 * A stopped child is resumed; if that fails it is killed so it is not left
 * stopped. After a quit signal is forwarded, SIGKILL escalation is requested
 * once, after CHILD_KILL_TIMEOUT_MS. A clock failure resumes, escalates to
 * SIGKILL and reaps the direct child before returning EXIT_FAILURE.
 */
int collect_child_exit_status(pid_t child_pid, const struct cpulimit_cfg *cfg,
                              int signal_forwarded) {
    int child_exit_status = EXIT_FAILURE;
    int child_reaped = 0;
    int kill_sent = 0;
    int verbose = (cfg != NULL) ? cfg->verbose : 0;
    struct timespec start_time;

    /* Never wait on PID 1 or an invalid PID. */
    if (child_pid <= 1) {
        return EXIT_FAILURE;
    }
    if (get_current_time(&start_time) != 0) {
        perror("get_current_time");
        recover_child_on_clock_error(child_pid, verbose);
        return EXIT_FAILURE;
    }

    /* waitpid() reaps only direct children. */
    while (1) {
        int status;
        pid_t wpid = waitpid(child_pid, &status, WNOHANG | WUNTRACED);

        if (wpid == child_pid) {
            if (WIFSTOPPED(status)) {
                /* Never leave a stopped child behind: resume or kill it. */
                if (signal_command(child_pid, SIGCONT, verbose) != 0) {
                    if (signal_command(child_pid, SIGKILL, verbose) == 0) {
                        kill_sent = 1;
                    } else {
                        fprintf(stderr,
                                "Error: cannot resume or kill stopped child "
                                "PID %ld\n",
                                (long)child_pid);
                        return EXIT_FAILURE;
                    }
                }
                continue;
            }
            child_reaped = 1;

            if (WIFEXITED(status)) {
                child_exit_status = WEXITSTATUS(status);
                if (verbose) {
                    printf("Process %ld exited with status %d\n",
                           (long)child_pid, child_exit_status);
                }
            } else if (WIFSIGNALED(status)) {
                int signal_number = WTERMSIG(status);
                child_exit_status = 128 + signal_number;
                if (verbose) {
                    printf("Process %ld terminated by signal %d\n",
                           (long)child_pid, signal_number);
                }
            } else {
                if (verbose) {
                    printf("Process %ld terminated abnormally\n",
                           (long)child_pid);
                }
                child_exit_status = EXIT_FAILURE;
            }
            break;
        }
        if (wpid == 0) {
            const struct timespec poll_sleep = {0, CHILD_POLL_INTERVAL_NS};
            struct timespec current_time;
            if (get_current_time(&current_time) != 0) {
                perror("get_current_time");
                recover_child_on_clock_error(child_pid, verbose);
                return EXIT_FAILURE;
            }

            /* Forward a late quit signal once, after SIGCONT. */
            if (is_quit_flag_set() && !signal_forwarded) {
                signal_command(child_pid, SIGCONT, verbose);
                forward_quit_signal(child_pid, verbose);
                signal_forwarded = 1;
                if (get_current_time(&start_time) != 0) {
                    perror("get_current_time");
                    recover_child_on_clock_error(child_pid, verbose);
                    return EXIT_FAILURE;
                }
            } else if (signal_forwarded) {
                /* Escalate after the grace period to reach descendants. */
                double elapsed_ms;
                elapsed_ms = timediff_in_ms(&current_time, &start_time);
                /* A backward fallback clock needs a fresh baseline. */
                if (elapsed_ms < 0.0) {
                    start_time = current_time;
                } else if (elapsed_ms > (double)CHILD_KILL_TIMEOUT_MS &&
                           !kill_sent) {
                    /* Escalate only once to avoid repeated group signals. */
                    if (verbose) {
                        printf("Process %ld timed out, sending SIGKILL\n",
                               (long)child_pid);
                    }
                    if (signal_command(child_pid, SIGKILL, verbose) != 0) {
                        fprintf(stderr, "Error: cannot kill child PID %ld\n",
                                (long)child_pid);
                        return EXIT_FAILURE;
                    }
                    kill_sent = 1;
                }
            }
            sleep_timespec(&poll_sleep);

        } else {
            if (errno == EINTR) {
                continue;
            }
            if (errno != ECHILD) {
                perror("waitpid");
            }
            break;
        }
    }

    return child_reaped ? child_exit_status : EXIT_FAILURE;
}
