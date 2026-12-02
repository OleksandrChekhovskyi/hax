/* SPDX-License-Identifier: MIT */
#include <stdlib.h>

#include "harness.h"
#include "output.h"
#include "render/progress.h"
#include "system/locale.h"

static void print_bar(void *user)
{
    (void)user;
    progress_bar_print(0.54, 20);
}

/* Off a terminal the bar is bare glyphs, filled to the nearest whole cell. */
static void test_redirected_bar_is_plain(void)
{
    char *output = t_capture_stdout(print_bar, NULL);
    if (locale_have_utf8())
        EXPECT_STR_EQ(output, "███████████░░░░░░░░░");
    else
        EXPECT_STR_EQ(output, "###########---------");
    free(output);
}

int main(void)
{
    locale_init_utf8();
    test_redirected_bar_is_plain();
    T_REPORT();
}
