/* SPDX-License-Identifier: MIT */
#include <stddef.h>

#include "harness.h"
#include "terminal/picker.h"

static const struct picker_opts *seen_options;

static long pick_second(const struct picker_opts *options)
{
    seen_options = options;
    return 1;
}

static void test_runner_replaces_terminal(void)
{
    const struct picker_item items[] = {{.label = "first"}, {.label = "second"}};
    const struct picker_opts options = {.items = items, .item_count = 2};

    picker_set_runner(pick_second);
    EXPECT(picker_run(&options) == 1);
    EXPECT(seen_options == &options);
    picker_set_runner(NULL);
}

int main(void)
{
    test_runner_replaces_terminal();
    T_REPORT();
}
