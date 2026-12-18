/* SPDX-License-Identifier: MIT */
#include "effort.h"

#include <stdio.h>
#include <string.h>

const char *const EFFORT_LADDER[] = {"none", "minimal", "low", "medium", "high", "xhigh", "max"};
const size_t EFFORT_LADDER_N = sizeof(EFFORT_LADDER) / sizeof(EFFORT_LADDER[0]);

static int effort_rank(const char *level)
{
    if (!level)
        return -1;
    for (size_t i = 0; i < EFFORT_LADDER_N; i++)
        if (strcmp(EFFORT_LADDER[i], level) == 0)
            return (int)i;
    return -1;
}

int effort_set_add(struct effort_set *set, const char *level)
{
    set->known = 1;
    if (!level || !*level || strlen(level) >= EFFORT_MAX_LEN)
        return 0;
    if (effort_set_has(set, level))
        return 0;
    if (set->count >= EFFORT_MAX_LEVELS)
        return 0;
    snprintf(set->values[set->count], EFFORT_MAX_LEN, "%s", level);
    set->count++;
    return 1;
}

int effort_set_has(const struct effort_set *set, const char *level)
{
    if (!set->known || !level)
        return 0;
    for (size_t i = 0; i < set->count; i++)
        if (strcmp(set->values[i], level) == 0)
            return 1;
    return 0;
}

int effort_set_graded(const struct effort_set *set)
{
    for (size_t i = 0; i < set->count; i++)
        if (strcmp(set->values[i], "none") != 0)
            return 1;
    return 0;
}

/* The offered level at ladder `rank`, borrowed from `set`. Never "none": it turns reasoning off
 * rather than standing in for another level. */
static const char *offered_at(const struct effort_set *set, int rank)
{
    if (rank < 0 || rank >= (int)EFFORT_LADDER_N || strcmp(EFFORT_LADDER[rank], "none") == 0)
        return NULL;
    for (size_t i = 0; i < set->count; i++)
        if (strcmp(set->values[i], EFFORT_LADDER[rank]) == 0)
            return set->values[i];
    return NULL;
}

/* The offered level nearest `from` stepping by `step`, through rank `last` inclusive. */
static const char *offered_toward(const struct effort_set *set, int from, int step, int last)
{
    for (int rank = from + step; step > 0 ? rank <= last : rank >= last; rank += step) {
        const char *level = offered_at(set, rank);
        if (level)
            return level;
    }
    return NULL;
}

/* "medium" is the usual working level, so a request off it says which way to lean: round away from
 * medium first, then back toward it but not past it. Medium itself takes the nearest level, the
 * higher on a tie. */
const char *effort_clamp(const struct effort_set *set, const char *requested)
{
    if (!set->known || set->count == 0 || !requested || !*requested)
        return NULL;
    if (effort_set_has(set, requested))
        return requested;

    int rank = effort_rank(requested);
    if (rank < 0)
        return NULL;

    int top = (int)EFFORT_LADDER_N - 1;
    int medium = effort_rank("medium");
    const char *level;
    if (rank > medium) {
        level = offered_toward(set, rank, 1, top);
        return level ? level : offered_toward(set, rank, -1, medium);
    }
    if (rank < medium) {
        level = offered_toward(set, rank, -1, 0);
        return level ? level : offered_toward(set, rank, 1, medium);
    }
    for (int distance = 1; distance <= top; distance++) {
        level = offered_at(set, rank + distance);
        if (!level)
            level = offered_at(set, rank - distance);
        if (level)
            return level;
    }
    return NULL;
}
