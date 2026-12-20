/* SPDX-License-Identifier: MIT */
#include "render/md_print.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "buf.h"
#include "config.h"
#include "xalloc.h"
#include "render/ctrl_strip.h"
#include "render/markdown.h"
#include "terminal/vt_resolve.h"
#include "text/utf8_sanitize.h"

int md_stdout_formatted(void)
{
    if (!isatty(STDOUT_FILENO))
        return 0;
    const char *terminal_type = getenv("TERM");
    if (terminal_type && strcmp(terminal_type, "dumb") == 0)
        return 0;
    return config_bool("markdown");
}

static int is_blank(char byte)
{
    return byte == ' ' || byte == '\t' || byte == '\r' || byte == '\n';
}

/* Narrow text[0, *len) to its lines from the first to the last nonblank one, which stay byte for
 * byte, line breaks included: a list marker's space or a line's break can decide how it parses. */
static const char *trim_blank_lines(const char *text, size_t *len)
{
    size_t content_end = *len;
    while (content_end > 0 && is_blank(text[content_end - 1]))
        content_end--;
    if (content_end == 0) {
        *len = 0;
        return text;
    }

    size_t start = 0;
    for (size_t i = 0; is_blank(text[i]); i++)
        if (text[i] == '\n')
            start = i + 1;
    const char *line_end = memchr(text + content_end, '\n', *len - content_end);
    size_t end = line_end ? (size_t)(line_end - text) + 1 : *len;
    *len = end - start;
    return text + start;
}

static void append_rendered(const char *bytes, size_t len, int is_raw, void *user)
{
    (void)is_raw;
    buf_append(user, bytes, len);
}

void md_print(FILE *out, const char *text, size_t len, int width, int edge_cols)
{
    /* The wrapper would count escapes as visible cells and so erase the wrong ones on a wrap. */
    struct ctrl_strip strip;
    ctrl_strip_init(&strip);
    char *stripped = xmalloc(len + 1);
    size_t stripped_len = ctrl_strip_feed(&strip, text, len, stripped);
    char *visible = utf8_sanitize(stripped, stripped_len);
    free(stripped);
    /* Blank lines around the document would render as blank rows. */
    size_t document_len = strlen(visible);
    const char *document = trim_blank_lines(visible, &document_len);

    struct buf rendered;
    buf_init(&rendered);
    struct md_renderer *md = md_new(append_rendered, &rendered, width, edge_cols);
    md_set_whole_input(md);
    md_feed(md, document, document_len);
    md_flush(md);
    md_free(md);
    free(visible);

    /* Rewrapping moves the cursor back over what was written, which erases the wrong cells where
     * a terminal measures some character differently; settled rows cannot. */
    vt_resolve(rendered.data, rendered.len, out);
    buf_free(&rendered);
}
