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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * @brief Head of the registry of streaks whose keys need cleanup.
 */
static struct diagnostic_streak *registered_streaks = NULL;

/**
 * @brief Drop one streak's retained key without unlinking the state.
 *
 * @param streak Streak state to reset.
 */
static void release_streak_key(struct diagnostic_streak *streak) {
    free(streak->key);
    streak->key = NULL;
}

/**
 * @brief Link a streak into the cleanup registry once.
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
}

void diagnostic_streak_report(struct diagnostic_streak *streak, const char *key,
                              const char *message) {
    char *copy;

    if (streak == NULL || key == NULL || key[0] == '\0' || message == NULL) {
        return;
    }
    if (streak->key != NULL && strcmp(key, streak->key) == 0) {
        return;
    }
    copy = (char *)malloc(strlen(key) + 1);
    if (copy == NULL) {
        fprintf(stderr, "Memory allocation failed for diagnostic key\n");
        diagnostic_streak_cleanup_all();
        exit(EXIT_FAILURE);
    }
    strcpy(copy, key);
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

void diagnostic_streak_cleanup_all(void) {
    struct diagnostic_streak *streak, *next;

    for (streak = registered_streaks; streak != NULL; streak = next) {
        next = streak->next;
        release_streak_key(streak);
        streak->next = NULL;
        streak->registered = 0;
    }
    registered_streaks = NULL;
}
