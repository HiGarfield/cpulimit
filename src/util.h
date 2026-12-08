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

#ifndef CPULIMIT_UTIL_H
#define CPULIMIT_UTIL_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include <sys/param.h>
#include <sys/types.h>

#ifndef MAX
/**
 * @def MAX(a, b)
 * @brief Evaluate to the greater of two values.
 *
 * @param a First value.
 * @param b Second value.
 * @return The greater value.
 *
 * @note Each argument is evaluated more than once.
 */
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif

#ifndef MIN
/**
 * @def MIN(a, b)
 * @brief Evaluate to the lesser of two values.
 *
 * @param a First value.
 * @param b Second value.
 * @return The lesser value.
 *
 * @note Each argument is evaluated more than once.
 */
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

#ifndef CLAMP
/**
 * @def CLAMP(x, low, high)
 * @brief Constrain a value to an inclusive range.
 *
 * @param x Value to constrain.
 * @param low Lower bound.
 * @param high Upper bound.
 * @return low, high or x as appropriate.
 *
 * @note Each argument is evaluated more than once.
 */
#define CLAMP(x, low, high)                                                    \
    ((x) < (low) ? (low) : ((x) > (high) ? (high) : (x)))
#endif

/**
 * @brief Allocate memory through the project seam point.
 *
 * @param size Number of bytes to allocate.
 * @return The allocated block, or NULL on failure.
 *
 * @note Tests replace this project function, never the libc malloc symbol.
 */
void *cpulimit_malloc(size_t size);

/**
 * @brief Send a POSIX signal through the project seam point.
 *
 * @param pid Target PID or process group.
 * @param sig Signal number.
 * @return 0 on success, -1 with errno set on failure.
 *
 * @note Tests replace this project function, never the libc kill() symbol.
 */
int cpulimit_kill(pid_t pid, int sig);

/**
 * @brief Draw a pseudo-random value through the project seam point.
 *
 * @return A non-negative long in the platform random() range.
 *
 * @note Tests replace this project function, never the libc random() symbol.
 */
long cpulimit_random(void);

/**
 * @brief Wait for one child through the project seam point.
 *
 * @param pid Child PID, or -1 for any child.
 * @param status Status buffer, or NULL.
 * @param options waitpid() options.
 * @return Child PID on success, -1 with errno set on failure.
 *
 * @note Tests replace this project function, never the libc waitpid() symbol.
 */
pid_t cpulimit_waitpid(pid_t pid, int *status, int options);

/**
 * @brief Raise the scheduling priority of the current process.
 *
 * Tries a real-time policy first, then lowers the nice value one step at a
 * time, retrying levels denied by EPERM or EACCES. Best effort throughout.
 */
void increase_priority(void);

/**
 * @brief Get system load averages.
 *
 * @param loadavg Array receiving the samples.
 * @param nelem Number of samples requested (1-3: 1, 5 and 15 minutes).
 * @return Number of samples written, capped at 3; 0 for nelem 0; -1 for a
 *         negative count or a system error.
 *
 * Wraps getloadavg(), or derives the values from sysinfo() on uClibc
 * versions that lack it. Both paths validate nelem before writing.
 */
int cpulimit_getloadavg(double *loadavg, int nelem);

/**
 * @brief Convert a long to pid_t with overflow detection.
 *
 * @param long_pid Value to convert.
 * @return The converted PID, or -1 for a negative value or overflow.
 */
pid_t long_to_pid_t(long long_pid);

/**
 * @brief Report one allocation failure per consecutive streak.
 *
 * @param message Fully formatted allocation diagnostic.
 *
 * @note Polling loops retry allocations, so an unconditional report would
 *       flood stderr under sustained memory pressure.
 */
void report_allocation_failure(const char *message);

/**
 * @brief End one allocation failure streak after a successful allocation.
 *
 * @param message Diagnostic previously passed to report_allocation_failure().
 *
 * @note A success at a different allocation site must not clear this streak.
 */
void clear_allocation_failure_streak(const char *message);

#ifdef __cplusplus
}
#endif

#endif
