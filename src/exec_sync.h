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

#ifndef CPULIMIT_EXEC_SYNC_H
#define CPULIMIT_EXEC_SYNC_H

#ifdef __cplusplus
extern "C" {
#endif

#include <sys/types.h>

/**
 * @brief Wait for the child to finish its exec setup.
 *
 * @param child_pid PID of the forked child.
 * @param sync_read_fd Read end of the exec synchronization pipe.
 * @return 0 on success, -1 on error (the child is killed and reaped when
 *         its cleanup SIGKILL can be delivered).
 *
 * Reads the readiness byte written after setpgid() and handler reset, then
 * drains the pipe to EOF: FD_CLOEXEC closes the write end on a successful
 * exec, and the child's exit closes it on failure. Closes sync_read_fd on
 * return.
 *
 * @note Bounded polls recheck the quit flag even though the handlers use
 *       SA_RESTART. A child that finishes setup still follows the normal
 *       signal-forwarding path; a stalled one is killed and reaped after
 *       a short grace period. An invalid PID (<= 1) is rejected immediately
 *       after closing sync_read_fd when it is non-negative. A negative
 *       sync_read_fd is rejected without touching the child. If the cleanup
 *       SIGKILL cannot be delivered the error is reported and the function
 *       returns without blocking on a still-running child.
 */
int wait_for_child_exec(pid_t child_pid, int sync_read_fd);

#ifdef __cplusplus
}
#endif

#endif
