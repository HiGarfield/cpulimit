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

#include "../src/cpu_count.h"
#include "../src/signal_handler.h"
#include "../src/util.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define FORK_FAIL_ARG "--cpulimit-test-fail-fork-after="

/* Set only through FORK_FAIL_ARG so the normal helper never injects. */
static int fail_fork_after = 0;
static int fork_attempts = 0;

/**
 * @brief Fork once, optionally failing a scripted attempt
 *
 * @return Same values as fork(), with EAGAIN on the injected failure.
 */
static pid_t helper_fork(void) {
    fork_attempts++;
    if (fail_fork_after > 0 && fork_attempts == fail_fork_after) {
        errno = EAGAIN;
        return (pid_t)(-1);
    }
    return fork();
}

/**
 * @brief CPU load generator using fork
 *
 * @param argc Command line argument count
 * @param argv Command line arguments (optional: number of processes)
 * @return 0 on success
 *
 * Creates a specified number of processes (default: CPU core count) that
 * each run a busy loop consuming CPU cycles for testing purposes. The
 * number of processes can be specified via argv[1]. The second optional
 * argument is an internal test marker that fails one fork deterministically.
 *
 * cppcheck's constParameter fires on main()'s argv, and that signature is
 * fixed by the standard, so it cannot be acted on; the suppression below is
 * scoped to this one definition.
 */
/* cppcheck-suppress constParameter */
int main(int argc, char *argv[]) {
    int proc_idx, num_procs, status;
    size_t child_capacity;
    pid_t pid = -1, *children = NULL;
    size_t marker_len = strlen(FORK_FAIL_ARG);

    configure_signal_handler();
    num_procs = argc >= 2 ? atoi(argv[1]) : get_ncpu();
    if (argc >= 3 && strncmp(argv[2], FORK_FAIL_ARG, marker_len) == 0) {
        fail_fork_after = atoi(argv[2] + marker_len);
    }
    /* Ensure at least 2 processes to validate -i option in cpulimit */
    num_procs = MAX(num_procs, 2);
    child_capacity = (size_t)(num_procs - 1);
    if (child_capacity > (size_t)-1 / sizeof(*children)) {
        fprintf(stderr, "process count is too large\n");
        return EXIT_FAILURE;
    }
    children = (pid_t *)malloc(child_capacity * sizeof(*children));
    if (children == NULL) {
        fprintf(stderr, "cannot allocate child PID list\n");
        return EXIT_FAILURE;
    }

    /* Create num_procs-1 child processes (total num_procs processes) */
    for (proc_idx = 1; proc_idx < num_procs; proc_idx++) {
        size_t idx;

        idx = (size_t)(proc_idx - 1);
        do {
            pid = helper_fork();
        } while (pid < 0 && errno == EINTR);
        if (pid < 0) { /* fork failed */
            size_t cleanup_idx;

            fprintf(stderr, "fork failed\n");
            for (cleanup_idx = 0; cleanup_idx < idx; cleanup_idx++) {
                (void)kill(children[cleanup_idx], SIGKILL);
                while (waitpid(children[cleanup_idx], &status, 0) < 0 &&
                       errno == EINTR) {
                    ;
                }
            }
            free(children);
            return EXIT_FAILURE;
        }
        if (pid == 0) { /* Child process (pid == 0) */
            break;      /* Child should not create more processes */
        }
        children[idx] = pid;
    }
    free(children);

    /* All processes (parent and children) enter infinite loop */
    while (!is_quit_flag_set()) {
        volatile int dummy_var;
        for (dummy_var = 0; dummy_var < 1000; dummy_var = dummy_var + 1) {
            ;
        }
    }
    return 0;
}
