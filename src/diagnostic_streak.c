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

#include "diagnostic_streak.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * @brief Head of the registry of static streaks whose keys need cleanup.
 */
static struct diagnostic_streak *registered_streaks = NULL;

/**
 * @brief Non-zero once the exit-cleanup handler is registered.
 */
static int cleanup_registered = 0;

/**
 * @brief Release every retained diagnostic key at process exit.
 */
static void release_registered_keys(void) {
    struct diagnostic_streak *streak, *next;

    for (streak = registered_streaks; streak != NULL; streak = next) {
        next = streak->next;
        free(streak->key);
        streak->key = NULL;
        streak->next = NULL;
        streak->registered = 0;
    }
    registered_streaks = NULL;
    cleanup_registered = 0;
}

/**
 * @brief Drop one streak's retained key without unregistering the state.
 *
 * @param streak Streak state to reset.
 */
static void release_streak_key(struct diagnostic_streak *streak) {
    free(streak->key);
    streak->key = NULL;
}

/**
 * @brief Link a streak into the exit-cleanup registry once.
 *
 * @param streak Streak state that just retained a key.
 */
static void register_streak(struct diagnostic_streak *streak) {
    if (streak->registered) {
        return;
    }
    streak->next = registered_streaks;
    registered_streaks = streak;
    streak->registered = 1;
    if (!cleanup_registered && atexit(release_registered_keys) == 0) {
        cleanup_registered = 1;
    }
}

void diagnostic_streak_report(struct diagnostic_streak *streak, const char *key,
                              const char *message) {
    size_t length, size_max;
    char *copy;

    if (streak == NULL || key == NULL || key[0] == '\0' || message == NULL) {
        return;
    }
    if (streak->key != NULL && strcmp(key, streak->key) == 0) {
        return;
    }
    length = strlen(key);
    size_max = 0;
    size_max--;
    if (length >= size_max) {
        release_streak_key(streak);
        fprintf(stderr, "%s\n", message);
        return;
    }
    copy = (char *)malloc(length + 1);
    if (copy == NULL) {
        /* Without a key the next identical message will print again. */
        release_streak_key(streak);
        fprintf(stderr, "%s\n", message);
        return;
    }
    memcpy(copy, key, length + 1);
    free(streak->key);
    streak->key = copy;
    register_streak(streak);
    fprintf(stderr, "%s\n", message);
}

void diagnostic_streak_clear(struct diagnostic_streak *streak) {
    if (streak != NULL) {
        release_streak_key(streak);
    }
}

void diagnostic_streak_clear_key(struct diagnostic_streak *streak,
                                 const char *key) {
    if (streak == NULL || key == NULL || streak->key == NULL) {
        return;
    }
    if (strcmp(streak->key, key) == 0) {
        release_streak_key(streak);
    }
}
