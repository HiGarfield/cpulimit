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

#include "signal_report.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>

void report_signal_failure(int sig, pid_t pid, int err, int verbose,
                           int may_remain_stopped) {
    if (!verbose) {
        return;
    }
    if (sig == SIGCONT && err == ESRCH) {
        return;
    }
    if (sig == SIGCONT && may_remain_stopped) {
        fprintf(
            stderr,
            "Warning: cannot resume PID %ld with SIGCONT: %s\n         It may remain stopped; run 'kill -CONT %ld' to recover.\n",
            (long)pid, strerror(err), (long)pid);
        return;
    }

    fprintf(
        stderr,
        "Warning: cannot send signal %d to PID %ld: %s\n         (process stays tracked but cannot be limited)\n",
        sig, (long)pid, strerror(err));
}
