/* SPDX-License-Identifier: MIT */
#include "render/markdown.h"

#include <stdlib.h>
#include <string.h>

#include "buf.h"
#include "xalloc.h"
#include "render/markdown_link.h"
#include "render/markdown_scan.h"
#include "render/markdown_table.h"
#include "render/markdown_wrap.h"
#include "terminal/ansi.h"
#include "terminal/escape.h"
#include "terminal/theme.h"
#include "terminal/width.h"
#include "text/utf8.h"
#include "text/width.h"

/* Inline markers are short, but a split fence info line can grow indefinitely on malformed
 * input. Keep a bounded lookahead tail and emit excess bytes literally. */
#define TAIL_MAX 8192

/* Wider than any terminal row, so a longer code word needs no more lookahead to place. */
#define CODE_WORD_LOOKAHEAD 1024

struct md_renderer {
    md_emit_fn emit_cb;
    void *user;

    /* Deferred lookahead, including fence opener lines split across feeds. */
    struct buf tail;

    /* Last consumed source byte, retained for emphasis checks across feeds. */
    char prev_byte;

    /* Last byte rendered as content. Delimiters emit style runs instead, so this is the nearest
     * glyph to the left of the current byte. */
    char prev_text_byte;

    /* A tight em dash owes its right-hand space to whichever glyph renders next. Which byte that
     * is depends on parse decisions still ahead, so the space waits for the next content instead
     * of guessing from the source. */
    int pending_dash_space;

    int at_line_start;

    /* Trailing source spaces across feeds. Delimiters clear the count so spaces before a
     * marker cannot become hard-break spaces. */
    int trailing_spaces;

    /* Active fence width; a closer needs at least this many backticks and no info string. */
    size_t fence_open_count;

    /* Style flags track parser state independently; nested bold and inline code can still alter
     * SGR attributes owned by a heading, so their closers restore its theme. */
    int in_heading;
    int in_code_fence;
    int in_inline_code;
    int in_bold;
    int in_italic;
    int in_link;
    int in_dim;

    /* `*` or `_`, whichever opened the active span; only the same one closes it. */
    char bold_marker;
    char italic_marker;

    /* Disables SGR output without disabling style-state tracking. */
    int styled;

    /* Block-isolated lines force a hard trailing newline instead of joining with prose. */
    int cur_line_is_block;

    /* A closed heading owes a blank line to the content that follows. Models emit the
     * separating blank inconsistently, so the renderer supplies it when missing. */
    int pending_heading_blank;

    /* Output is empty or ends in a blank line. Collapses prose blank-line runs; fence and table
     * interiors bypass it. */
    int at_blank;

    /* Drops list-marker padding that continues into the next feed. */
    int skip_pad;

    struct md_wrap wrap;

    struct md_table table;

    /* Table cells parse inline Markdown without recognizing block constructs. */
    int inline_only;

    /* See md_set_whole_input(). */
    int whole_input;

    /* Per delimiter run, the input offset up to which a lookahead found no closer: a later opener
     * of the same kind before it cannot find one either, which keeps lookahead linear. */
    size_t no_closer_before[4];

    /* Prevent inner emphasis from canceling a table cell's outer bold style. */
    int suppress_bold;
};

static int is_alnum(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

static int is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static int is_ascii_punct(char c)
{
    return c > ' ' && c < 0x7f && !is_alnum(c);
}

#define GLYPH_EM_DASH "\xe2\x80\x94" /* — clause dash */

/* NUL is the stream or table-cell edge, where a space would be visible padding. */
static int em_dash_crowds(char neighbor)
{
    return neighbor != 0 && !is_space(neighbor);
}

static struct md_wrap_context wrap_context(const struct md_renderer *m)
{
    return (struct md_wrap_context){
        .emit = m->emit_cb,
        .user = m->user,
        .styled = m->styled,
        .in_heading = m->in_heading,
        .in_bold = m->in_bold || m->suppress_bold,
        .in_italic = m->in_italic,
        .in_inline_code = m->in_inline_code,
        .in_link = m->in_link,
        .in_dim = m->in_dim,
    };
}

static void emit_text(struct md_renderer *m, const char *s, size_t n)
{
    if (m->pending_dash_space) {
        m->pending_dash_space = 0;
        if (n && em_dash_crowds(s[0]))
            emit_text(m, " ", 1);
    }

    /* Track the source bytes before the wrap layer substitutes tabs. */
    for (size_t j = 0; j < n; j++) {
        if (s[j] == ' ')
            m->trailing_spaces++;
        else if (s[j] != '\r')
            m->trailing_spaces = 0;
        if (s[j] != '\n')
            m->at_blank = 0;
    }
    if (n)
        m->prev_text_byte = s[n - 1];

    struct md_wrap_context ctx = wrap_context(m);
    md_wrap_emit_text(&m->wrap, &ctx, s, n, m->in_code_fence);
}

static void emit_raw(struct md_renderer *m, const char *s)
{
    if (!m->styled)
        return;
    struct md_wrap_context ctx = wrap_context(m);
    md_wrap_emit_raw(&m->wrap, &ctx, s, strlen(s), m->in_code_fence);
}

/* Delimiters bypass emit_text, so their helpers must clear trailing_spaces. */
static void open_bold(struct md_renderer *m)
{
    if (!m->suppress_bold)
        emit_raw(m, ANSI_BOLD);
    m->in_bold = 1;
    m->trailing_spaces = 0;
}

static void close_bold(struct md_renderer *m)
{
    if (!m->suppress_bold)
        emit_raw(m, ANSI_BOLD_OFF);
    m->in_bold = 0;
    m->trailing_spaces = 0;
    /* SGR 22 also closes the heading's bold; restore its full theme. */
    if (m->in_heading && !m->suppress_bold)
        emit_raw(m, theme_open(THEME_HEADING));
}

static void open_italic(struct md_renderer *m)
{
    emit_raw(m, ANSI_ITALIC);
    m->in_italic = 1;
    m->trailing_spaces = 0;
}

static void close_italic(struct md_renderer *m)
{
    emit_raw(m, ANSI_ITALIC_OFF);
    m->in_italic = 0;
    m->trailing_spaces = 0;
}

static void open_inline_code(struct md_renderer *m)
{
    emit_raw(m, theme_open(THEME_CODE_INLINE));
    m->in_inline_code = 1;
    m->trailing_spaces = 0;
}

static void close_inline_code(struct md_renderer *m)
{
    emit_raw(m, theme_close(THEME_CODE_INLINE));
    m->in_inline_code = 0;
    m->trailing_spaces = 0;
    /* A code closer resets foreground, so restore a colored heading theme. */
    if (m->in_heading && strcmp(theme_open(THEME_HEADING), ANSI_BOLD) != 0)
        emit_raw(m, theme_open(THEME_HEADING));
}

static void open_link(struct md_renderer *m)
{
    emit_raw(m, theme_open(THEME_LINK));
    m->in_link = 1;
}

static void close_link(struct md_renderer *m)
{
    emit_raw(m, theme_close(THEME_LINK));
    m->in_link = 0;
    /* The link closer resets foreground, so restore a colored heading theme. */
    if (m->in_heading && strcmp(theme_open(THEME_HEADING), ANSI_BOLD) != 0)
        emit_raw(m, theme_open(THEME_HEADING));
}

/* Control bytes or non-ASCII could end or corrupt the OSC 8 string, so such a URL gets no
 * hyperlink. */
static int hyperlink_safe(const char *url, size_t n)
{
    for (size_t k = 0; k < n; k++) {
        unsigned char c = (unsigned char)url[k];
        if (c <= ' ' || c >= 0x7f)
            return 0;
    }
    return 1;
}

/* An owed dash space goes out before a style opens: a wrap at that space would otherwise leave
 * the opener on the row before, where replay does not reach it. */
static void settle_dash_space(struct md_renderer *m)
{
    if (m->pending_dash_space) {
        m->pending_dash_space = 0;
        emit_text(m, " ", 1);
    }
}

/* An owed dash space precedes the run, so it goes out first. */
static void start_run(struct md_renderer *m, size_t cells)
{
    settle_dash_space(m);
    struct md_wrap_context ctx = wrap_context(m);
    md_wrap_start_run(&m->wrap, &ctx, (int)cells);
}

/* The OSC 8 hyperlink carries the whole URL, so it opens in full where the terminal wraps it. */
static void emit_link(struct md_renderer *m, const char *url, size_t n)
{
    /* Settle a pending edge wrap too, so the link starts on the URL's own row. */
    settle_dash_space(m);
    struct md_wrap_context ctx = wrap_context(m);
    md_wrap_commit_pending(&m->wrap, &ctx);
    open_link(m);
    int hyperlink = m->styled && hyperlink_safe(url, n);
    if (hyperlink) {
        char *opener = xasprintf(ANSI_HYPERLINK_OPEN "%.*s" ANSI_STRING_TERMINATOR, (int)n, url);
        emit_raw(m, opener);
        free(opener);
    }
    emit_text(m, url, n);
    if (hyperlink)
        emit_raw(m, ANSI_HYPERLINK_END);
    close_link(m);
}

static void open_dim(struct md_renderer *m)
{
    settle_dash_space(m);
    emit_raw(m, ANSI_DIM);
    m->in_dim = 1;
}

/* SGR 22 ends bold along with dim, so restore an enclosing bold, bold base, or heading style. */
static void close_dim(struct md_renderer *m)
{
    emit_raw(m, ANSI_BOLD_OFF);
    m->in_dim = 0;
    if (m->in_heading)
        emit_raw(m, theme_open(THEME_HEADING));
    else if (m->in_bold || m->suppress_bold)
        emit_raw(m, ANSI_BOLD);
}

static void emit_dim(struct md_renderer *m, const char *s, size_t n)
{
    open_dim(m);
    emit_text(m, s, n);
    close_dim(m);
}

static void open_code_fence(struct md_renderer *m)
{
    /* Set first so the opening escape bypasses the wrapper's reflow buffer. */
    m->in_code_fence = 1;
    emit_raw(m, theme_open(THEME_CODE_BLOCK));
}

static void close_code_fence(struct md_renderer *m)
{
    emit_raw(m, theme_close(THEME_CODE_BLOCK));
    m->in_code_fence = 0;
}

static void open_heading(struct md_renderer *m)
{
    emit_raw(m, theme_open(THEME_HEADING));
    m->in_heading = 1;
}

static void close_heading(struct md_renderer *m)
{
    emit_raw(m, theme_close(THEME_HEADING));
    m->in_heading = 0;
}

/* ---------- table integration ---------- */

static void table_emit_direct(const char *bytes, size_t n, int is_raw, void *user)
{
    struct md_renderer *m = user;
    if (n && !is_raw)
        m->at_blank = 0;
    m->emit_cb(bytes, n, is_raw, m->user);
}

static void table_emit_text(void *user, const char *s, size_t n)
{
    emit_text(user, s, n);
}

static void table_emit_raw(void *user, const char *s, size_t n)
{
    struct md_renderer *m = user;
    if (!m->styled || n == 0)
        return;
    struct md_wrap_context ctx = wrap_context(m);
    md_wrap_emit_raw(&m->wrap, &ctx, s, n, 0);
}

/* As in emit_link(), settle a pending edge wrap first, so the link starts on the URL's own row. */
static void open_replayed_link(struct md_renderer *m)
{
    struct md_wrap_context ctx = wrap_context(m);
    md_wrap_commit_pending(&m->wrap, &ctx);
    m->in_link = 1;
}

/* Escapes from a sub-renderer must update semantic state before the wrapper snapshots a break. */
static void replay_raw(struct md_renderer *m, const char *s, size_t n)
{
    size_t start = 0;
    while (start < n) {
        size_t len = s[start] == '\x1b' ? escape_sequence_len(s + start, n - start) : 1;
        size_t end = start + len;
        const char *code_on = theme_open(THEME_CODE_INLINE);
        const char *code_off = theme_close(THEME_CODE_INLINE);
        const char *link_on = theme_open(THEME_LINK);
        const char *link_off = theme_close(THEME_LINK);
        if (len == strlen(ANSI_BOLD) && !memcmp(s + start, ANSI_BOLD, len))
            m->in_bold = 1;
        else if (len == strlen(ANSI_DIM) && !memcmp(s + start, ANSI_DIM, len))
            m->in_dim = 1;
        else if (len == strlen(ANSI_BOLD_OFF) && !memcmp(s + start, ANSI_BOLD_OFF, len))
            m->in_bold = m->in_dim = 0;
        else if (len == strlen(ANSI_ITALIC) && !memcmp(s + start, ANSI_ITALIC, len))
            m->in_italic = 1;
        else if (len == strlen(ANSI_ITALIC_OFF) && !memcmp(s + start, ANSI_ITALIC_OFF, len))
            m->in_italic = 0;
        else if (len == strlen(code_on) && !memcmp(s + start, code_on, len))
            m->in_inline_code = 1;
        else if (len == strlen(code_off) && !memcmp(s + start, code_off, len))
            m->in_inline_code = 0;
        else if (len == strlen(link_on) && !memcmp(s + start, link_on, len))
            open_replayed_link(m);
        else if (len == strlen(link_off) && !memcmp(s + start, link_off, len))
            m->in_link = 0;
        start = end;
    }
    table_emit_raw(m, s, n);
}

struct cell_count {
    struct utf8_cell_stream stream; /* inline code emits a codepoint's bytes one at a time */
    size_t cells;
    size_t first_word_cells;
    int past_first_word;
};

static void count_cells(const char *bytes, size_t n, int is_raw, void *user)
{
    struct cell_count *count = user;
    if (is_raw)
        return;
    for (size_t k = 0; k < n; k++) {
        const char *unit;
        size_t unit_len;
        int cells;
        if (!utf8_cell_stream_feed(&count->stream, (unsigned char)bytes[k], &unit, &unit_len,
                                   &cells))
            continue;
        count->cells += (size_t)cells;
        if (unit_len == 1 && unit[0] == ' ')
            count->past_first_word = 1;
        else if (!count->past_first_word)
            count->first_word_cells += (size_t)cells;
    }
}

/* Forward a link label's rendering into this renderer's wrapper. */
static void label_emit(const char *bytes, size_t n, int is_raw, void *user)
{
    struct md_renderer *m = user;
    if (!is_raw) {
        emit_text(m, bytes, n);
        return;
    }
    int code = m->in_inline_code;
    int link = m->in_link;
    replay_raw(m, bytes, n);
    /* The label renders without its heading, whose color a code or link closer resets. */
    if (m->in_heading && ((code && !m->in_inline_code) || (link && !m->in_link)))
        emit_raw(m, theme_open(THEME_HEADING));
}

static void table_open_bold(void *user)
{
    open_bold(user);
}

static void table_close_bold(void *user)
{
    close_bold(user);
}

static struct md_renderer *new_inline_renderer(const struct md_renderer *m, int bold_base,
                                               md_emit_fn emit, void *emit_user)
{
    struct md_renderer *sub = md_new(emit, emit_user, 0, 0);
    if (!m->styled)
        md_set_styled(sub, 0);
    sub->inline_only = 1;
    /* A cell or link label renders once it has arrived whole. */
    sub->whole_input = 1;
    sub->suppress_bold = bold_base;
    return sub;
}

static void render_inline(void *user, const char *s, size_t n, int bold_base, md_table_emit_fn emit,
                          void *emit_user)
{
    struct md_renderer *sub = new_inline_renderer(user, bold_base, emit, emit_user);
    md_feed(sub, s, n);
    md_flush(sub);
    md_free(sub);
}

static void finish_input(struct md_renderer *m);

static void table_reflow_inline(void *user, const char *s, size_t n)
{
    struct md_renderer *m = user;
    struct md_renderer *sub = new_inline_renderer(m, m->in_bold, m->emit_cb, m->user);
    /* A cell has its own parser state but shares the row with its prefix and the next cell.
     * Return the wrapper, including its replay buffers, without flushing the row. */
    sub->wrap = m->wrap;
    md_feed(sub, s, n);
    finish_input(sub);
    m->wrap = sub->wrap;
    sub->wrap = (struct md_wrap){0};
    md_free(sub);
}

static void table_commit_pending(void *user)
{
    struct md_renderer *m = user;
    struct md_wrap_context ctx = wrap_context(m);
    md_wrap_commit_pending(&m->wrap, &ctx);
}

static void table_row_reset(void *user)
{
    struct md_renderer *m = user;
    md_wrap_row_reset(&m->wrap);
}

static struct md_table_context table_context(struct md_renderer *m)
{
    return (struct md_table_context){
        .user = m,
        .emit_direct = table_emit_direct,
        .emit_text = table_emit_text,
        .emit_raw = table_emit_raw,
        .reflow_inline = table_reflow_inline,
        .open_bold = table_open_bold,
        .close_bold = table_close_bold,
        .render_inline = render_inline,
        .commit_pending = table_commit_pending,
        .row_reset = table_row_reset,
        .styled = m->styled,
        .wrap_width = md_wrap_width(&m->wrap),
    };
}

/* A handler consumes input, defers for lookahead, or passes to the next state. */
enum step_result {
    STEP_ADVANCED,
    STEP_DEFER,
    STEP_PASS,
};

/* ---------- thematic breaks ---------- */

/* Short and dashed, so a divider does not compete with the text or pass for one of hax's own solid
 * rules. */
#define HRULE_WIDTH  8
#define GLYPH_BULLET "\xe2\x80\xa2" /* • list marker */

static void temit(struct md_renderer *m, const char *s, size_t n)
{
    if (n) {
        m->at_blank = 0;
        m->emit_cb(s, n, 0, m->user);
    }
}

static void temit_raw(struct md_renderer *m, const char *s)
{
    if (m->styled)
        m->emit_cb(s, strlen(s), 1, m->user);
}

static void render_hrule(struct md_renderer *m)
{
    static const char DASHES[] = "--------";
    int width = HRULE_WIDTH;
    if (md_wrap_width(&m->wrap) > 0 && md_wrap_width(&m->wrap) < width)
        width = md_wrap_width(&m->wrap);
    temit_raw(m, ANSI_DIM);
    temit(m, DASHES, (size_t)width);
    temit_raw(m, ANSI_BOLD_OFF); /* SGR 22 closes dim */
    temit(m, "\n", 1);
}

/* Emit a dim list bullet through the wrapper so hanging indentation sees it. */
static void emit_bullet(struct md_renderer *m)
{
    emit_raw(m, ANSI_DIM);
    emit_text(m, GLYPH_BULLET " ", 4);
    emit_raw(m, ANSI_BOLD_OFF); /* SGR 22 closes dim */
}

/* ---------- per-state byte dispatch ---------- */

/* Fence closers allow three leading spaces and require enough backticks followed only by
 * whitespace. Consume the marker line outside the styled content. */
static enum step_result step_in_code_fence(struct md_renderer *m, struct buf *w, size_t *i,
                                           int final)
{
    char c = w->data[*i];

    if (m->at_line_start) {
        size_t scan = *i;
        size_t indent = 0;
        while (scan < w->len && indent < 3 && w->data[scan] == ' ') {
            scan++;
            indent++;
        }
        if (scan >= w->len) {
            if (!final)
                return STEP_DEFER;
        } else if (w->data[scan] == '`') {
            size_t ticks = 0;
            while (scan + ticks < w->len && w->data[scan + ticks] == '`')
                ticks++;
            if (scan + ticks >= w->len && !final)
                return STEP_DEFER;
            if (ticks >= m->fence_open_count) {
                /* Include \r so CRLF-terminated closers are recognized. */
                size_t after = scan + ticks;
                while (after < w->len && w->data[after] != '\n' &&
                       (w->data[after] == ' ' || w->data[after] == '\t' || w->data[after] == '\r'))
                    after++;
                if (after >= w->len) {
                    if (!final)
                        return STEP_DEFER;
                    /* EOF terminates a valid closer followed only by optional whitespace. */
                    close_code_fence(m);
                    m->fence_open_count = 0;
                    *i = after;
                    m->at_line_start = 1;
                    return STEP_ADVANCED;
                }
                if (w->data[after] == '\n') {
                    close_code_fence(m);
                    m->fence_open_count = 0;
                    *i = after + 1;
                    m->at_line_start = 1;
                    return STEP_ADVANCED;
                }
                /* A closer cannot have an info string. */
            }
        }
    }
    emit_text(m, &c, 1);
    /* An empty code line shows as a blank line. */
    if (c == '\n' && m->at_line_start)
        m->at_blank = 1;
    m->at_line_start = (c == '\n');
    (*i)++;
    return STEP_ADVANCED;
}

/* A newline closes inline code, then passes through normal newline handling. */
static enum step_result step_in_inline_code(struct md_renderer *m, struct buf *w, size_t *i)
{
    char c = w->data[*i];
    if (c == '`') {
        close_inline_code(m);
        (*i)++;
        return STEP_ADVANCED;
    }
    if (c == '\n') {
        close_inline_code(m);
        return STEP_PASS;
    }
    emit_text(m, &c, 1);
    (*i)++;
    return STEP_ADVANCED;
}

static enum step_result step_line_start(struct md_renderer *m, struct buf *w, size_t *i, int final)
{
    struct md_line_info line = md_scan_line(w->data + *i, w->len - *i, final);
    int normalize_indent = line.normalize_indent;
    /* A bare setext underline stays literal at EOF, including its source indent. */
    if (final && line.kind == MD_LINE_THEMATIC && line.marker == '=')
        normalize_indent = 0;
    if (normalize_indent)
        *i += line.indent_length;
    /* After requested normalization, indented incomplete prefixes defer here; unindented
     * dispatchers can resolve their own lookahead. */
    if (!line.classification_complete && line.indent_length > 0)
        return STEP_DEFER;

    if (final && line.kind == MD_LINE_TEXT) {
        /* A block prefix that remained ambiguous through EOF falls back to literal text. */
        struct md_line_info streaming = md_scan_line(w->data + *i, w->len - *i, 0);
        if (!streaming.classification_complete) {
            emit_text(m, w->data + *i, w->len - *i);
            *i = w->len;
            return STEP_ADVANCED;
        }
    }

    if (final && line.kind == MD_LINE_THEMATIC) {
        if (line.marker == '=')
            emit_text(m, w->data + *i, w->len - *i);
        else
            render_hrule(m);
        *i = w->len;
        m->at_line_start = 1;
        return STEP_ADVANCED;
    }

    char c = w->data[*i];

    /* Stay at line start so blank-line runs collapse instead of soft-joining. */
    if (c == '\n') {
        /* A source blank line already separates the heading from what follows. */
        m->pending_heading_blank = 0;
        if (!m->at_blank) {
            emit_text(m, "\n", 1);
            m->at_blank = 1;
        }
        m->at_line_start = 1;
        m->cur_line_is_block = 0;
        (*i)++;
        return STEP_ADVANCED;
    }
    /* Pay the heading's blank-line debt before this line's first output. */
    if (m->pending_heading_blank) {
        m->pending_heading_blank = 0;
        emit_text(m, "\n", 1);
        m->at_blank = 1;
    }

    if (c == '`') {
        /* Wider fences may contain shorter backtick runs. */
        size_t ticks = 0;
        while (*i + ticks < w->len && w->data[*i + ticks] == '`')
            ticks++;
        if (*i + ticks >= w->len)
            return STEP_DEFER;
        if (ticks >= 3) {
            /* Defer until the complete info line is available. */
            size_t scan = *i + ticks;
            while (scan < w->len && w->data[scan] != '\n')
                scan++;
            if (scan >= w->len)
                return STEP_DEFER;
            open_code_fence(m);
            m->fence_open_count = ticks;
            *i = scan + 1;
            m->at_line_start = 1;
            return STEP_ADVANCED;
        }
    }

    /* All six CommonMark heading levels; seven or more hashes stay literal. The cap stops
     * the count at six so a seventh hash disproves the heading without another lookahead. */
    if (c == '#') {
        size_t level = 0;
        while (level < 6 && *i + level < w->len && w->data[*i + level] == '#')
            level++;
        if (*i + level >= w->len)
            return STEP_DEFER;
        if (w->data[*i + level] == ' ' && level >= 1) {
            /* Models often omit the blank line above a heading; output just starting needs none. */
            if (!m->at_blank)
                emit_text(m, "\n", 1);
            open_heading(m);
            *i += level + 1;
            m->at_line_start = 0;
            return STEP_ADVANCED;
        }
    }

    /* Consume marker-only lines whole so their runs are not parsed as emphasis. `=` runs remain
     * literal; the other thematic markers render as dividers. */
    if (c == '-' || c == '*' || c == '_' || c == '=') {
        size_t k = *i;
        size_t count = 0;
        while (k < w->len &&
               (w->data[k] == c || w->data[k] == ' ' || w->data[k] == '\t' || w->data[k] == '\r')) {
            if (w->data[k] == c)
                count++;
            k++;
        }
        if (k >= w->len)
            return STEP_DEFER;
        if (w->data[k] == '\n' && count >= 3) {
            if (c != '=')
                render_hrule(m);
            else
                emit_text(m, w->data + *i, k - *i + 1);
            *i = k + 1;
            m->at_line_start = 1;
            return STEP_ADVANCED;
        }
    }

    /* Normalize unordered markers to a dim bullet; preserve indent for nesting and hanging
     * continuation lines. */
    {
        size_t marker = *i;
        while (marker < w->len && w->data[marker] == ' ')
            marker++;
        if (marker < w->len &&
            (w->data[marker] == '*' || w->data[marker] == '-' || w->data[marker] == '+')) {
            if (marker + 1 >= w->len)
                return STEP_DEFER;
            if (w->data[marker + 1] == ' ') {
                /* Collapse marker padding across feeds instead of deferring output. */
                size_t text = marker + 1;
                while (text < w->len && w->data[text] == ' ')
                    text++;
                if (marker > *i)
                    emit_text(m, w->data + *i, marker - *i);
                emit_bullet(m);
                m->at_line_start = 0;
                m->skip_pad = (text >= w->len);
                *i = text;
                return STEP_ADVANCED;
            }
        }
    }

    /* Dim ordered markers while preserving their number and indentation. */
    {
        size_t marker = *i;
        while (marker < w->len && w->data[marker] == ' ')
            marker++;
        if (marker < w->len && w->data[marker] >= '0' && w->data[marker] <= '9') {
            size_t digits_end = marker;
            while (digits_end < w->len && w->data[digits_end] >= '0' && w->data[digits_end] <= '9')
                digits_end++;
            if (digits_end >= w->len || digits_end + 1 >= w->len)
                return STEP_DEFER;
            if ((w->data[digits_end] == '.' || w->data[digits_end] == ')') &&
                w->data[digits_end + 1] == ' ') {
                /* Collapse marker padding across feeds instead of deferring output. */
                size_t text = digits_end + 1;
                while (text < w->len && w->data[text] == ' ')
                    text++;
                if (marker > *i)
                    emit_text(m, w->data + *i, marker - *i);
                emit_raw(m, ANSI_DIM);
                emit_text(m, w->data + marker, (digits_end - marker) + 1);
                emit_text(m, " ", 1);
                emit_raw(m, ANSI_BOLD_OFF); /* SGR 22 closes dim */
                m->at_line_start = 0;
                m->skip_pad = (text >= w->len);
                *i = text;
                return STEP_ADVANCED;
            }
        }
    }

    /* Only leading-pipe tables are detected; probing every mid-line pipe for a delimiter row
     * would stall ordinary prose by one line. */
    if (c == '|') {
        enum md_table_result r = md_table_try_start(&m->table, w, i);
        if (r == MD_TABLE_DEFER) {
            if (!final)
                return STEP_DEFER;
            /* md_table_finish already had the final chance; unresolved bytes stay literal. */
            emit_text(m, w->data + *i, w->len - *i);
            *i = w->len;
            return STEP_ADVANCED;
        }
        if (r == MD_TABLE_ADVANCED)
            return STEP_ADVANCED;
    }

    /* Quote lines stay apart from surrounding prose. Their markers, nested levels included,
     * keep their source form but dim like list markers. */
    if (c == '>') {
        size_t end = *i;
        while (end < w->len && (w->data[end] == '>' || w->data[end] == ' ' || w->data[end] == '\t'))
            end++;
        if (end >= w->len && !final)
            return STEP_DEFER;
        m->cur_line_is_block = 1;
        emit_dim(m, w->data + *i, end - *i);
        m->at_line_start = 0;
        *i = end;
        return STEP_ADVANCED;
    }

    /* Preserve an unrecognized pipe line, but isolate it from surrounding prose. */
    if (c == '|') {
        m->cur_line_is_block = 1;
        return STEP_PASS;
    }

    return STEP_PASS;
}

/* Reject intraword and whitespace-flanked emphasis without full delimiter-run parsing. */
static int can_open_emphasis(char left, char right)
{
    return !is_alnum(left) && !is_space(right);
}

/* An underscore inside a word, as in `snake_case`, never closes. A streamed span closes at any
 * other matching delimiter, as a span left open would style the rest of the paragraph; one opened
 * after lookahead closes only after text, where the lookahead found its closer. */
static int can_close_emphasis(char marker, char left, char right, int whole_input)
{
    if (marker == '_' && is_alnum(right))
        return 0;
    return !whole_input || (left != 0 && !is_space(left));
}

/* Whether a line of this kind ends the paragraph before it instead of joining it. */
static int line_starts_block(const struct md_line_info *line)
{
    switch (line->kind) {
    case MD_LINE_BLANK:
    case MD_LINE_HEADING:
    case MD_LINE_FENCE:
    case MD_LINE_THEMATIC:
    case MD_LINE_BLOCKQUOTE:
    case MD_LINE_PIPE:
        return 1;
    case MD_LINE_BULLET:
    case MD_LINE_ORDERED:
        return line->indent_length <= 3;
    default:
        return 0;
    }
}

/* Whether a closer for a run of `count` delimiters `c` follows before the paragraph ends, which
 * `line_is_block` puts at the end of the line. Without one, *scanned is how far the search
 * reached. */
static int closer_follows(const char *s, size_t n, char c, size_t count, int line_is_block,
                          size_t *scanned)
{
    size_t k = 0;
    for (; k < n; k++) {
        if (s[k] == '\\') {
            if (k + 1 < n && s[k + 1] != '\n')
                k++;
        } else if (s[k] == '`') {
            /* Inline code ends at its closer or the line's end. */
            size_t end = k + 1;
            while (end < n && s[end] != '`' && s[end] != '\n')
                end++;
            if (end >= n)
                break;
            k = s[end] == '\n' ? end - 1 : end;
        } else if (s[k] == '\n') {
            if (line_is_block)
                break;
            struct md_line_info line = md_scan_line(s + k + 1, n - k - 1, 1);
            if (line_starts_block(&line))
                break;
        } else if (s[k] == c) {
            size_t run = 1;
            while (k + run < n && s[k + run] == c)
                run++;
            char right = k + run < n ? s[k + run] : 0;
            /* A run reads as pairs, then a single delimiter when its length is odd. */
            if ((count == 2 ? run >= 2 : run % 2 == 1) && k > 0 &&
                can_close_emphasis(c, s[k - 1], right, 1))
                return 1;
            k += run - 1;
        }
    }
    *scanned = k < n ? k : n;
    return 0;
}

static int lookahead_finds_closer(struct md_renderer *m, const struct buf *w, size_t start, char c,
                                  size_t count)
{
    size_t *checked = &m->no_closer_before[(c == '_') * 2 + count - 1];
    if (start < *checked)
        return 0;
    size_t scanned;
    int line_is_block = m->cur_line_is_block || m->in_heading;
    if (closer_follows(w->data + start, w->len - start, c, count, line_is_block, &scanned))
        return 1;
    *checked = start + scanned;
    return 0;
}

/* A run of two `*` or `_` toggles bold and a single one italic. A streamed span opens eagerly, as
 * its closer may not have arrived yet. */
static enum step_result step_emphasis(struct md_renderer *m, struct buf *w, size_t *i, int final)
{
    char c = w->data[*i];
    size_t remaining = w->len - *i;
    size_t run = remaining >= 2 && w->data[*i + 1] == c ? 2 : 1;
    /* The byte after the run decides, and a single delimiter may still become a pair. */
    if ((remaining < 2 || (run == 2 && remaining < 3)) && !final)
        return STEP_DEFER;

    char left = *i > 0 ? w->data[*i - 1] : m->prev_byte;
    char right = *i + run < w->len ? w->data[*i + run] : 0;
    int bold = run == 2;
    int active = bold ? m->in_bold : m->in_italic;
    char *marker = bold ? &m->bold_marker : &m->italic_marker;
    if (active && *marker == c && can_close_emphasis(c, left, right, m->whole_input)) {
        if (bold)
            close_bold(m);
        else
            close_italic(m);
        *i += run;
        return STEP_ADVANCED;
    }
    if (!active && right != 0 && can_open_emphasis(left, right) &&
        (!m->whole_input || lookahead_finds_closer(m, w, *i + run, c, run))) {
        if (bold)
            open_bold(m);
        else
            open_italic(m);
        *marker = c;
        *i += run;
        return STEP_ADVANCED;
    }
    emit_text(m, w->data + *i, run);
    *i += run;
    return STEP_ADVANCED;
}

static void emit_code(struct md_renderer *m, const char *s, size_t n)
{
    open_inline_code(m);
    emit_text(m, s, n);
    close_inline_code(m);
}

/* A link keeps its Markdown shape with the syntax dimmed, except a file link whose label only names
 * the file, which shows as a `path:line` reference. */
static void emit_inline_link(struct md_renderer *m, const char *s,
                             const struct md_inline_link *link, char next)
{
    const char *label = s + 1;
    size_t label_len = link->label_end - 1;
    const char *target = s + link->target_start;
    size_t target_len = link->target_end - link->target_start;
    enum md_link_kind kind = md_link_kind(target, target_len);
    struct buf reference;
    buf_init(&reference);
    if (kind == MD_LINK_FILE &&
        md_link_file_reference(target, target_len, label, label_len, &reference)) {
        start_run(m, display_cells_len(reference.data, reference.len));
        emit_code(m, reference.data, reference.len);
        buf_free(&reference);
        return;
    }
    const char *shown = kind == MD_LINK_FILE ? reference.data : target;
    size_t shown_len = kind == MD_LINK_FILE ? reference.len : target_len;
    /* Reserve room for adjacent sentence punctuation without styling it as part of the link. */
    size_t target_cells = display_cells_len(shown, shown_len);
    if (next && strchr(".,;:!?", next))
        target_cells++;
    int label_bold_base = m->in_bold || m->in_heading || m->suppress_bold;
    struct cell_count label_count = {0};
    render_inline(m, label, label_len, label_bold_base, count_cells, &label_count);
    /* Only group links that fit the prose width. Extra terminal columns are for the URL. */
    size_t link_cells = label_count.cells + target_cells + 4;
    settle_dash_space(m);
    struct md_wrap_context ctx = wrap_context(m);
    /* Keep a reflowed field name beside the first link's label when they fit together. */
    int cell_start = m->inline_only && !m->prev_text_byte;
    int keep_prefix = cell_start ? (int)label_count.cells + 2 : 0;
    int whole = md_wrap_run_fits(&m->wrap, &ctx, (int)link_cells, keep_prefix);
    /* A link that does not fit wraps its label instead, starting with the bracket and the label's
     * first word as one run. */
    start_run(m, whole ? link_cells : label_count.first_word_cells + 1);
    emit_dim(m, "[", 1);
    md_wrap_hold_breaks(&m->wrap, whole);
    /* The label's own italic closes the enclosing one, so reopen it. */
    int italic = m->in_italic;
    render_inline(m, label, label_len, label_bold_base, label_emit, m);
    if (italic && !m->in_italic)
        open_italic(m);
    md_wrap_hold_breaks(&m->wrap, 0);
    /* Otherwise the label stays put and only the parenthesized target is kept whole, so a row may
     * start before it, where dim is invisible on the blank indent. */
    open_dim(m);
    emit_text(m, "]", 1);
    if (!whole) {
        md_wrap_keep_row(&m->wrap);
        start_run(m, target_cells + 2);
    }
    emit_text(m, "(", 1);
    close_dim(m);
    if (kind == MD_LINK_WEB)
        emit_link(m, shown, shown_len);
    else if (kind == MD_LINK_FILE)
        emit_code(m, shown, shown_len);
    else
        emit_text(m, shown, shown_len);
    emit_dim(m, ")", 1);
    buf_free(&reference);
}

static enum step_result step_inline(struct md_renderer *m, struct buf *w, size_t *i, int final)
{
    char c = w->data[*i];
    size_t remaining = w->len - *i;

    /* Continue collapsing list-marker padding from the previous feed. */
    if (m->skip_pad) {
        if (c == ' ') {
            (*i)++;
            return STEP_ADVANCED;
        }
        m->skip_pad = 0;
    }

    if (c == '\n') {
        if (m->in_heading) {
            if (m->in_bold)
                close_bold(m);
            if (m->in_italic)
                close_italic(m);
            close_heading(m);
            emit_text(m, "\n", 1);
            m->pending_heading_blank = 1;
            m->at_line_start = 1;
            m->cur_line_is_block = 0;
            (*i)++;
            return STEP_ADVANCED;
        }
        /* The scanner can identify a block boundary before its exact kind is complete, keeping
         * boundary output eager while line dispatch waits for more. */
        struct md_line_info line = md_scan_line(w->data + *i + 1, remaining - 1, final);
        if (line.kind == MD_LINE_INCOMPLETE) {
            /* An all-whitespace prefix remains ambiguous at any indentation depth. */
            if (line.indent_length == remaining - 1 || line.indent_length <= 3)
                return STEP_DEFER;
        }
        /* EOF resolves whitespace, thematic lines, and ambiguous prefixes without another
         * deferred tail. */
        if (final && line.kind == MD_LINE_TEXT && line.indent_length == remaining - 1) {
            emit_text(m, "\n", 1);
            *i = w->len;
            m->at_line_start = 1;
            m->cur_line_is_block = 0;
            return STEP_ADVANCED;
        }
        if (final && line.kind == MD_LINE_THEMATIC) {
            emit_text(m, "\n", 1);
            *i += 1 + line.indent_length;
            m->at_line_start = 1;
            m->cur_line_is_block = 0;
            return STEP_ADVANCED;
        }
        if (final && line.kind == MD_LINE_TEXT) {
            if (m->trailing_spaces >= 2) {
                emit_text(m, "\n", 1);
                emit_text(m, w->data + *i + 1, remaining - 1);
            } else {
                char prev = *i > 0 ? w->data[*i - 1] : m->prev_byte;
                if (prev != ' ' && prev != '\t' && prev != 0)
                    emit_text(m, " ", 1);
                size_t scan = *i + 1 + line.indent_length;
                emit_text(m, w->data + scan, w->len - scan);
            }
            *i = w->len;
            return STEP_ADVANCED;
        }

        int hard = line_starts_block(&line) || m->cur_line_is_block;

        size_t scan = *i + 1 + line.indent_length;
        int normalize_indent = line.normalize_indent;
        if (hard) {
            if (m->in_bold)
                close_bold(m);
            if (m->in_italic)
                close_italic(m);
            emit_text(m, "\n", 1);
            m->at_line_start = 1;
            m->cur_line_is_block = 0;
            *i = normalize_indent ? scan : *i + 1;
            return STEP_ADVANCED;
        }
        /* Block lookahead takes precedence over an inline hard break. The tracked space count
         * works across feeds while preserving eager output. */
        if (m->trailing_spaces >= 2) {
            emit_text(m, "\n", 1);
            m->at_line_start = 1;
            m->cur_line_is_block = 0;
            (*i)++;
            return STEP_ADVANCED;
        }
        /* Join wrapped prose with one space, preserving inline styles. */
        size_t k = *i + 1;
        while (k < w->len && (w->data[k] == ' ' || w->data[k] == '\t'))
            k++;
        if (k >= w->len)
            return STEP_DEFER;
        char prev = *i > 0 ? w->data[*i - 1] : m->prev_byte;
        if (prev != ' ' && prev != '\t')
            emit_text(m, " ", 1);
        *i = k;
        return STEP_ADVANCED;
    }

    if (c == '\\') {
        if (remaining < 2) {
            if (!final)
                return STEP_DEFER;
            emit_text(m, &c, 1);
            (*i)++;
            return STEP_ADVANCED;
        }
        char next = w->data[*i + 1];
        if (next == '\n') {
            /* A backslash before a line break marks a hard break, as two trailing spaces do. */
            m->trailing_spaces = 2;
            (*i)++;
            return STEP_ADVANCED;
        }
        if (is_ascii_punct(next)) {
            emit_text(m, &next, 1);
            *i += 2;
            return STEP_ADVANCED;
        }
        emit_text(m, &c, 1);
        (*i)++;
        return STEP_ADVANCED;
    }

    if (c == '`') {
        /* The span's first word is its unbreakable run, so the span opens once that has arrived. */
        size_t lookahead_end = remaining > CODE_WORD_LOOKAHEAD ? *i + CODE_WORD_LOOKAHEAD : w->len;
        size_t word_end = *i + 1;
        while (word_end < lookahead_end && !is_space(w->data[word_end]) && w->data[word_end] != '`')
            word_end++;
        if (word_end >= w->len && !final)
            return STEP_DEFER;
        if (word_end > *i + 1)
            start_run(m, display_cells_len(w->data + *i + 1, word_end - *i - 1));
        open_inline_code(m);
        (*i)++;
        return STEP_ADVANCED;
    }

    if (c == '*' || c == '_')
        return step_emphasis(m, w, i, final);

    /* Models write clause dashes without surrounding spaces, which welds both words to the dash in
     * a monospace cell. Space each side the dash crowds, the right one once the next glyph is
     * known. A line break renders as the soft-join space, so it takes no space of its own. */
    if (c == GLYPH_EM_DASH[0]) {
        if (remaining < 3) {
            if (!final)
                return STEP_DEFER;
        } else if (memcmp(w->data + *i, GLYPH_EM_DASH, 3) == 0) {
            if (em_dash_crowds(m->prev_text_byte))
                emit_text(m, " ", 1);
            emit_text(m, GLYPH_EM_DASH, 3);
            m->pending_dash_space = 1;
            *i += 3;
            return STEP_ADVANCED;
        }
    }

    if (c == '[') {
        struct md_inline_link link;
        int found = md_link_scan_inline(w->data + *i, remaining, final, &link);
        if (found < 0)
            return STEP_DEFER;
        if (found) {
            size_t end = *i + link.target_end + 1;
            if (end == w->len && !final && md_wrap_width(&m->wrap) > 0)
                return STEP_DEFER;
            emit_inline_link(m, w->data + *i, &link, end < w->len ? w->data[end] : 0);
            *i = end;
            return STEP_ADVANCED;
        }
        emit_text(m, &c, 1);
        (*i)++;
        return STEP_ADVANCED;
    }

    /* An autolink shows just its URL. */
    if (c == '<') {
        size_t end;
        int found = md_link_scan_autolink(w->data + *i, remaining, final, &end);
        if (found < 0)
            return STEP_DEFER;
        if (found) {
            start_run(m, display_cells_len(w->data + *i + 1, end - 1));
            emit_link(m, w->data + *i + 1, end - 1);
            *i += end + 1;
            return STEP_ADVANCED;
        }
        emit_text(m, &c, 1);
        (*i)++;
        return STEP_ADVANCED;
    }

    /* Style a bare URL as one token: consuming it here keeps emphasis parsing away from its
     * underscores and stars, and the wrapper receives an unbreakable word. */
    if (c == 'h' || c == 'H') {
        char left = *i > 0 ? w->data[*i - 1] : m->prev_byte;
        if (!is_alnum(left)) {
            int scheme = md_link_scheme_length(w->data + *i, remaining, final);
            if (scheme < 0)
                return STEP_DEFER;
            if (scheme > 0) {
                size_t url_end = *i + (size_t)scheme;
                /* Backticks and backslashes are never legal unencoded URL bytes; ending there lets
                 * an abutting code span or escape take effect. */
                while (url_end < w->len && !is_space(w->data[url_end]) && w->data[url_end] != '<' &&
                       w->data[url_end] != '>' && w->data[url_end] != '`' &&
                       w->data[url_end] != '\\')
                    url_end++;
                if (url_end >= w->len && !final)
                    return STEP_DEFER;
                size_t scheme_end = *i + (size_t)scheme;
                size_t stop = md_link_trim_end(w->data, scheme_end, url_end);
                if (stop == scheme_end) {
                    /* A scheme with no authority is prose; trimmed bytes reprocess normally. */
                    emit_text(m, w->data + *i, scheme_end - *i);
                    *i = scheme_end;
                    return STEP_ADVANCED;
                }
                start_run(m, display_cells_len(w->data + *i, stop - *i));
                emit_link(m, w->data + *i, stop - *i);
                *i = stop;
                return STEP_ADVANCED;
            }
        }
    }

    /* Coalesce plain text so the wrapper receives words rather than individual bytes. */
    size_t end = *i + 1;
    while (end < w->len) {
        char byte = w->data[end];
        if (byte == '\n' || byte == '`' || byte == '*' || byte == '_' || byte == '\\' ||
            byte == '[' || byte == '<' || byte == GLYPH_EM_DASH[0])
            break;
        /* A word-starting 'h' may open a URL; let the link handler judge it. */
        if ((byte == 'h' || byte == 'H') && !is_alnum(w->data[end - 1]))
            break;
        end++;
    }
    emit_text(m, w->data + *i, end - *i);
    *i = end;
    return STEP_ADVANCED;
}

int md_cols(void)
{
    int w = display_width();
    /* term_width() is the raw physical edge, so this holds even on the sub-20-column terminals
     * display_width() floors away from. */
    int edge = term_width() - 1;
    return w < edge ? w : edge;
}

struct md_renderer *md_new(md_emit_fn emit_cb, void *user, int wrap_width, int edge_cols)
{
    struct md_renderer *m = xcalloc(1, sizeof(*m));
    m->emit_cb = emit_cb;
    m->user = user;
    m->at_line_start = 1;
    m->at_blank = 1;
    m->skip_pad = 0;
    m->styled = 1;
    md_wrap_reset(&m->wrap, wrap_width, edge_cols);
    md_table_reset(&m->table);
    return m;
}

void md_reset(struct md_renderer *m, int wrap_width, int edge_cols)
{
    buf_reset(&m->tail);
    m->prev_byte = 0;
    m->prev_text_byte = 0;
    m->pending_dash_space = 0;
    m->at_line_start = 1;
    m->trailing_spaces = 0;
    m->fence_open_count = 0;
    m->in_heading = 0;
    m->in_code_fence = 0;
    m->in_inline_code = 0;
    m->in_bold = 0;
    m->in_italic = 0;
    m->in_link = 0;
    m->in_dim = 0;
    m->bold_marker = 0;
    m->italic_marker = 0;
    m->styled = 1;
    m->cur_line_is_block = 0;
    m->pending_heading_blank = 0;
    m->at_blank = 1;
    m->skip_pad = 0;
    md_wrap_reset(&m->wrap, wrap_width, edge_cols);
    md_table_reset(&m->table);
    m->inline_only = 0;
    m->suppress_bold = 0;
}

void md_free(struct md_renderer *m)
{
    if (!m)
        return;
    buf_free(&m->tail);
    md_wrap_free(&m->wrap);
    md_table_free(&m->table);
    free(m);
}

/* Final mode resolves deferred prefixes against EOF instead of saving another tail. */
static void md_process(struct md_renderer *m, const char *s, size_t n, int final)
{
    /* Present deferred and new input as one contiguous stream. */
    memset(m->no_closer_before, 0, sizeof(m->no_closer_before));
    struct buf w;
    buf_init(&w);
    if (m->tail.len) {
        buf_append(&w, m->tail.data, m->tail.len);
        buf_reset(&m->tail);
    }
    if (n)
        buf_append(&w, s, n);

    size_t i = 0;
    while (i < w.len) {
        enum step_result step;

        if (md_table_is_collecting(&m->table)) {
            struct md_table_context ctx = table_context(m);
            enum md_table_result table_step = md_table_step(&m->table, &ctx, &w, &i);
            if (table_step == MD_TABLE_DEFER)
                break;
            if (table_step == MD_TABLE_ADVANCED)
                continue;
            m->at_line_start = 1;
        }

        if (m->in_code_fence) {
            step = step_in_code_fence(m, &w, &i, final);
            if (step == STEP_DEFER)
                break;
            continue;
        }

        if (m->in_inline_code) {
            step = step_in_inline_code(m, &w, &i);
            if (step == STEP_DEFER)
                break;
            if (step == STEP_ADVANCED)
                continue;
            /* Normal newline handling resumes after inline code closes. */
        }

        if (m->at_line_start && !m->inline_only) {
            step = step_line_start(m, &w, &i, final);
            if (step == STEP_DEFER)
                break;
            if (step == STEP_ADVANCED)
                continue;
            m->at_line_start = 0;
        }

        /* step_inline must advance or defer; STEP_PASS would spin without changing i. */
        step = step_inline(m, &w, &i, final);
        if (step == STEP_DEFER)
            break;
    }

    /* Keep ambiguous input deferred; incomplete table rows must remain lossless and ordered. */
    size_t remaining = w.len - i;
    struct md_table_context table_ctx = table_context(m);
    if (remaining > 0 && md_table_bail_partial(&m->table, &table_ctx, w.data + i, remaining)) {
        i = w.len;
        remaining = 0;
    }
    if (final && remaining > 0) {
        /* Preserve bytes literally if a handler unexpectedly still defers at EOF. */
        emit_text(m, w.data + i, remaining);
        i = w.len;
        remaining = 0;
    }
    if (remaining > TAIL_MAX && !md_table_is_collecting(&m->table)) {
        emit_text(m, w.data + i, remaining - TAIL_MAX);
        i += remaining - TAIL_MAX;
        remaining = TAIL_MAX;
    }
    if (remaining > 0)
        buf_append(&m->tail, w.data + i, remaining);

    /* Preserve the left neighbor for emphasis at the next feed boundary. */
    if (i > 0)
        m->prev_byte = w.data[i - 1];

    buf_free(&w);
}

void md_feed(struct md_renderer *m, const char *s, size_t n)
{
    md_process(m, s, n, 0);
}

static void finish_input(struct md_renderer *m)
{
    int was_collecting_table = md_table_is_collecting(&m->table);
    struct md_table_context table_ctx = table_context(m);
    md_table_finish(&m->table, &table_ctx, &m->tail);
    /* A rejected final row is table fallback output, not fresh Markdown input. */
    if (was_collecting_table && m->tail.len > 0) {
        emit_text(m, m->tail.data, m->tail.len);
        buf_reset(&m->tail);
    }
    md_process(m, NULL, 0, 1);

    /* Never leave terminal styling open at EOF. */
    if (m->in_link)
        close_link(m);
    if (m->in_inline_code)
        close_inline_code(m);
    if (m->in_code_fence)
        close_code_fence(m);
    if (m->in_heading)
        close_heading(m);
    if (m->in_bold)
        close_bold(m);
    if (m->in_italic)
        close_italic(m);
}

void md_flush(struct md_renderer *m)
{
    finish_input(m);
    struct md_wrap_context ctx = wrap_context(m);
    md_wrap_flush(&m->wrap, &ctx);
}

void md_set_styled(struct md_renderer *m, int on)
{
    if (m->styled == on)
        return;
    /* Resolve deferred markers under the old SGR mode, then reset at the caller's output seam. */
    md_flush(m);
    md_reset(m, md_wrap_width(&m->wrap), md_wrap_edge_cols(&m->wrap));
    m->styled = on;
}

void md_set_edge_cols(struct md_renderer *m, int edge_cols)
{
    md_wrap_set_edge_cols(&m->wrap, edge_cols);
}

void md_set_whole_input(struct md_renderer *m)
{
    m->whole_input = 1;
}

int md_in_table(const struct md_renderer *m)
{
    /* The agent surfaces a spinner during otherwise-silent accumulation. */
    return m && md_table_is_collecting(&m->table);
}
