/* SPDX-License-Identifier: MIT */
#include <stdio.h>

#include "effort.h"
#include "harness.h"

static void test_effort_set(void)
{
    struct effort_set levels = {0};
    EXPECT(!levels.known);
    EXPECT(!effort_set_has(&levels, "low"));

    EXPECT(effort_set_add(&levels, "low") == 1);
    EXPECT(levels.known && levels.count == 1 && effort_set_has(&levels, "low"));
    EXPECT(effort_set_add(&levels, "low") == 0);
    EXPECT(levels.count == 1);

    struct effort_set empty = {0};
    EXPECT(effort_set_add(&empty, "") == 0);
    EXPECT(empty.known && empty.count == 0);

    EXPECT(effort_set_add(&levels, "an-absurdly-long-effort-name") == 0);
    EXPECT(levels.count == 1);
    for (int i = 0; i < EFFORT_MAX_LEVELS + 3; i++) {
        char value[8];
        snprintf(value, sizeof(value), "l%d", i);
        effort_set_add(&levels, value);
    }
    EXPECT(levels.count == EFFORT_MAX_LEVELS);
}

static void test_effort_set_graded(void)
{
    struct effort_set levels = {.known = 1};
    EXPECT(!effort_set_graded(&levels));
    effort_set_add(&levels, "none");
    EXPECT(!effort_set_graded(&levels));
    effort_set_add(&levels, "low");
    EXPECT(effort_set_graded(&levels));
}

static struct effort_set make_set(const char *const *levels)
{
    struct effort_set set = {.known = 1};
    for (size_t i = 0; levels[i]; i++)
        effort_set_add(&set, levels[i]);
    return set;
}

#define LEVELS(...) ((const char *const[]){__VA_ARGS__, NULL})

static void expect_clamp(const char *const *offered, const char *requested, const char *expected)
{
    struct effort_set set = make_set(offered);
    const char *clamped = effort_clamp(&set, requested);
    if (expected)
        EXPECT_STR_EQ(clamped, expected);
    else
        EXPECT(clamped == NULL);
}

static void test_effort_clamp(void)
{
    const char *const *qwen4 = LEVELS("none", "low", "high", "xhigh");
    expect_clamp(qwen4, "high", "high");
    expect_clamp(qwen4, "medium", "high");
    expect_clamp(qwen4, "max", "xhigh");
    expect_clamp(qwen4, "minimal", "low");
    expect_clamp(qwen4, "ludicrous", NULL);

    /* Leaning up or down rounds away from medium first. */
    expect_clamp(LEVELS("low", "medium", "high", "max"), "xhigh", "max");
    expect_clamp(LEVELS("low", "medium", "xhigh"), "high", "xhigh");
    expect_clamp(LEVELS("minimal", "medium", "high"), "low", "minimal");

    /* Rounding back toward medium stops there, leaving the default. */
    expect_clamp(LEVELS("low", "high"), "xhigh", "high");
    expect_clamp(LEVELS("low", "medium"), "max", "medium");
    expect_clamp(LEVELS("max"), "low", NULL);
    expect_clamp(LEVELS("low"), "max", NULL);

    /* Medium takes the nearest level, the higher on a tie. */
    expect_clamp(LEVELS("low", "high"), "medium", "high");
    expect_clamp(LEVELS("low", "xhigh"), "medium", "low");
    expect_clamp(LEVELS("minimal", "high"), "medium", "high");

    /* Only a request for none lands on none. */
    expect_clamp(LEVELS("none", "low"), "minimal", "low");
    expect_clamp(LEVELS("none"), "high", NULL);
    expect_clamp(LEVELS("none"), "none", "none");
    expect_clamp(LEVELS("low", "high"), "none", "low");

    struct effort_set empty = {.known = 1};
    EXPECT(effort_clamp(&empty, "low") == NULL);
    struct effort_set unknown = {0};
    EXPECT(effort_clamp(&unknown, "low") == NULL);
}

int main(void)
{
    test_effort_set();
    test_effort_set_graded();
    test_effort_clamp();
    T_REPORT();
}
