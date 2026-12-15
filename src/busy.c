/* SPDX-License-Identifier: MIT */
#include "busy.h"

#include <stdio.h>
#include <stdlib.h>

#include "agent_core.h"
#include "xalloc.h"
#include "render/footer.h"
#include "terminal/ansi.h"
#include "terminal/interrupt.h"

struct busy {
    struct footer *footer;
};

struct busy *busy_begin(const char *label)
{
    struct busy *b = xmalloc(sizeof(*b));
    b->footer = footer_new(label);
    footer_show_deferred(b->footer);
    interrupt_clear_requests();
    interrupt_arm();
    return b;
}

int busy_tick(void *user)
{
    (void)user;
    /* A fetch has no clean boundary to pause at, so the first Esc's pause request cancels it. */
    return interrupt_pause_requested();
}

int busy_end(struct busy *b)
{
    interrupt_resolve_pending_escape();
    int cancelled = interrupt_pause_requested();
    interrupt_disarm();
    footer_hide(b->footer);
    footer_free(b->footer);
    free(b);
    /* With the spinner erased and the caller silent, an abandoned command would leave no trace;
     * mark it as an interrupted turn is marked. */
    if (cancelled) {
        printf(ANSI_DIM INTERRUPT_MARKER ANSI_RESET "\n");
        fflush(stdout);
    }
    return cancelled;
}
