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

#ifndef CPULIMIT_SIGNAL_REPORT_H
#define CPULIMIT_SIGNAL_REPORT_H

#ifdef __cplusplus
extern "C" {
#endif

#include <sys/types.h>

/**
 * @brief Report a signal that could not be delivered.
 *
 * @param sig Signal whose delivery failed.
 * @param pid Target PID.
 * @param err errno captured at the failure.
 * @param verbose Non-zero to print.
 * @param may_remain_stopped Non-zero when the member may still be stopped.
 *
 * @note Silent when verbose is zero and for a SIGCONT that failed with
 *       ESRCH, which only means the member already exited.
 */
void report_signal_failure(int sig, pid_t pid, int err, int verbose,
                           int may_remain_stopped);

#ifdef __cplusplus
}
#endif

#endif
