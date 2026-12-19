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

#ifndef CPULIMIT_DIAGNOSTIC_STREAK_H
#define CPULIMIT_DIAGNOSTIC_STREAK_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @struct diagnostic_streak
 * @brief Tracks the key of the diagnostic currently being suppressed.
 *
 * The owner must give the structure static storage duration so the registry
 * used by diagnostic_streak_cleanup_all() stays valid. Zero-initialization is
 * a valid initial state.
 */
struct diagnostic_streak {
    /**
     * @brief Heap copy of the last reported key, or NULL when none is active.
     */
    char *key;

    /**
     * @brief Link in the cleanup registry.
     */
    struct diagnostic_streak *next;

    /**
     * @brief Non-zero once the structure is linked into the registry.
     */
    int registered;
};

/**
 * @brief Print a diagnostic once per consecutive streak of the same key.
 *
 * @param streak Streak state with static storage duration.
 * @param key Non-empty identity of the recurring condition.
 * @param message Diagnostic line to print when the streak is clear.
 *
 * @note Repeated calls with the same key are silent until the streak is
 *       cleared or a different key is reported. Failing to retain the key is
 *       fatal: the error is printed and the process exits with failure.
 */
void diagnostic_streak_report(struct diagnostic_streak *streak, const char *key,
                              const char *message);

/**
 * @brief End a diagnostic streak unconditionally.
 *
 * @param streak Streak state to clear.
 */
void diagnostic_streak_clear(struct diagnostic_streak *streak);

/**
 * @brief End a diagnostic streak only when it belongs to one key.
 *
 * @param streak Streak state to inspect.
 * @param key Key whose streak should end; NULL matches nothing.
 */
void diagnostic_streak_clear_key(struct diagnostic_streak *streak,
                                 const char *key);

/**
 * @brief Release every retained diagnostic key at shutdown.
 *
 * @note Call from the main program before returning. Each tracked streak is
 *       left in its zero-initialized state.
 */
void diagnostic_streak_cleanup_all(void);

#ifdef __cplusplus
}
#endif

#endif
