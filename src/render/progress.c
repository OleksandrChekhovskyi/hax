/* SPDX-License-Identifier: MIT */
#include "render/progress.h"

#include <stdio.h>
#include <unistd.h>

#include "system/locale.h"
#include "terminal/ansi.h"

/* No partial blocks such as "▊": beside full ones they read as a distinct glyph rather than part
 * of the fill. No brackets either, which would make the bar stand out. */
void progress_bar_print(double frac, int width)
{
    if (frac < 0)
        frac = 0;
    if (frac > 1)
        frac = 1;
    if (width < 1)
        width = 1;

    int filled = (int)(frac * width + 0.5);
    int styled = isatty(fileno(stdout));

    if (styled)
        fputs(ANSI_DIM, stdout);
    if (locale_have_utf8()) {
        for (int i = 0; i < filled; i++)
            fputs("\xe2\x96\x88", stdout); /* █ full block */
        for (int i = filled; i < width; i++)
            fputs("\xe2\x96\x91", stdout); /* ░ light shade */
    } else {
        for (int i = 0; i < filled; i++)
            fputc('#', stdout);
        for (int i = filled; i < width; i++)
            fputc('-', stdout);
    }
    /* SGR 22 rather than a full reset, so a caller's enclosing attributes survive. */
    if (styled)
        fputs(ANSI_BOLD_OFF, stdout);
}
