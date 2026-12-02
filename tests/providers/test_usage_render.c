/* SPDX-License-Identifier: MIT */
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "harness.h"
#include "output.h"
#include "providers/usage_render.h"

static void print_report(void *user)
{
    (void)user;
    const char *details[] = {"plan"};
    usage_heading_print("provider", details, 1);
    struct usage_window window = {.label = "weekly", .used_percent = 54, .reset_at = time(NULL)};
    usage_window_print(&window);
    usage_value_print("balance", "%s", "$1.00");
    usage_note_print("note");
}

static void test_redirected_report_is_plain(void)
{
    char *output = t_capture_stdout(print_report, NULL);
    EXPECT(strchr(output, '\033') == NULL);
    EXPECT(strncmp(output, "provider · plan\n  weekly  ", strlen("provider · plan\n  weekly  ")) ==
           0);
    EXPECT(strstr(output, "\n  balance $1.00\n  note\n") != NULL);
    free(output);
}

int main(void)
{
    test_redirected_report_is_plain();
    T_REPORT();
}
