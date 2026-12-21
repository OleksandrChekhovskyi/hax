/* SPDX-License-Identifier: MIT */
#include "render/markdown_wrap.h"

#include <stdio.h>
#include <string.h>

#include "buf.h"
#include "terminal/ansi.h"
#include "terminal/theme.h"
#include "text/utf8.h"

/* Content cells granted past the indent only on a doomed continuation row (indent_cells >=
 * wrap_width). */
#define WRAP_MIN_CONTENT 8

/* Start an overwide run here only if this much of it fits before the prose margin. */
#define RUN_MIN_START_CELLS 10

void md_wrap_row_reset(struct md_wrap *w)
{
    buf_reset(&w->row_buf);
    buf_reset(&w->row_meta);
    w->col = 0;
    w->last_break_byte = -1;
    w->last_break_col = 0;
    w->indent_cells = 0;
    w->indent_locked = 0;
    w->row_has_content = 0;
    w->row_flow = MD_WRAP_ROW_OWN;
}

void md_wrap_reset(struct md_wrap *w, int width, int edge_cols)
{
    w->width = width;
    w->edge_cols = edge_cols;
    utf8_cell_stream_reset(&w->cell_stream);
    md_wrap_row_reset(w);
    w->hold_breaks = 0;
    w->pending_wrap = 0;
    w->snap_in_bold = 0;
    w->snap_in_italic = 0;
    w->snap_in_inline_code = 0;
    w->snap_in_link = 0;
}

void md_wrap_free(struct md_wrap *w)
{
    buf_free(&w->row_buf);
    buf_free(&w->row_meta);
}

static void wrap_emit_indent(const struct md_wrap_context *ctx, int n);

/* Materialize a deferred edge wrap before visible or direct block output. A hard newline absorbs it
 * instead. */
void md_wrap_commit_pending(struct md_wrap *w, const struct md_wrap_context *ctx)
{
    if (!w->pending_wrap)
        return;
    w->pending_wrap = 0;
    /* A link opener may have passed through raw while the wrap was pending; its underline is
     * visible on blank cells, so suspend it around the newline and indent. */
    int suspend_link = ctx->styled && ctx->in_link;
    if (suspend_link)
        ctx->emit(theme_close(THEME_LINK), strlen(theme_close(THEME_LINK)), 1, ctx->user);
    ctx->emit("\n", 1, 0, ctx->user);
    wrap_emit_indent(ctx, w->indent_cells);
    if (suspend_link)
        ctx->emit(theme_open(THEME_LINK), strlen(theme_open(THEME_LINK)), 1, ctx->user);
    buf_reset(&w->row_buf);
    buf_reset(&w->row_meta);
    w->col = w->indent_cells;
    w->last_break_byte = -1;
    w->last_break_col = 0;
    w->row_has_content = 0;
    w->row_flow = MD_WRAP_ROW_OWN;
    w->snap_in_bold = 0;
    w->snap_in_italic = 0;
    w->snap_in_inline_code = 0;
    w->snap_in_link = 0;
}

/* Emit eagerly while shadowing the row and byte kinds for retroactive replay. Raw bytes do not
 * commit a pending edge wrap: only visible content should open the next row, and a following hard
 * newline may still absorb the wrap. */
static void wrap_append(struct md_wrap *w, const struct md_wrap_context *ctx, const char *s,
                        size_t n, int is_raw)
{
    if (is_raw && w->pending_wrap) {
        ctx->emit(s, n, 1, ctx->user);
        return;
    }
    md_wrap_commit_pending(w, ctx);
    buf_append(&w->row_buf, s, n);
    char meta = is_raw ? 1 : 0;
    for (size_t i = 0; i < n; i++)
        buf_append(&w->row_meta, &meta, 1);
    ctx->emit(s, n, is_raw, ctx->user);
}

/* Replay runs of like byte kind so consumers can ignore zero-width raw bytes. */
static void wrap_flush_range(struct md_wrap *w, const struct md_wrap_context *ctx, size_t start,
                             size_t end)
{
    size_t i = start;
    while (i < end) {
        char kind = w->row_meta.data[i];
        size_t j = i + 1;
        while (j < end && w->row_meta.data[j] == kind)
            j++;
        ctx->emit(w->row_buf.data + i, j - i, kind ? 1 : 0, ctx->user);
        i = j;
    }
}

/* Derive continuation indent from leading spaces and an optional list or quote marker. SGR runs may
 * surround the marker; leading spaces and a quote prefix are each capped at eight cells. */
static int compute_indent_cells(const struct md_wrap *w, const struct md_wrap_context *ctx)
{
    /* Heading text is never a list item, even when it starts like one. */
    if (ctx->in_heading)
        return 0;
    size_t i = 0;
    /* Skip a style opener before leading spaces. */
    while (i < w->row_buf.len && w->row_meta.data[i] == 1)
        i++;
    /* Leading ASCII spaces are preserved as continuation indent. */
    size_t lead_spaces = 0;
    while (i < w->row_buf.len && lead_spaces < 8 && w->row_meta.data[i] == 0 &&
           w->row_buf.data[i] == ' ') {
        i++;
        lead_spaces++;
    }
    /* A dim marker has another style opener after its leading spaces. */
    while (i < w->row_buf.len && w->row_meta.data[i] == 1)
        i++;
    if (i >= w->row_buf.len)
        return 0;
    /* Table reflow uses the one-cell Unicode bullet. */
    if (i + 3 < w->row_buf.len && w->row_meta.data[i] == 0 &&
        (unsigned char)w->row_buf.data[i] == 0xe2 &&
        (unsigned char)w->row_buf.data[i + 1] == 0x80 &&
        (unsigned char)w->row_buf.data[i + 2] == 0xa2 && w->row_meta.data[i + 3] == 0 &&
        w->row_buf.data[i + 3] == ' ')
        return (int)lead_spaces + 2;
    char c = w->row_buf.data[i];
    if (c == '>') {
        /* A blockquote prefix, nested levels included. */
        size_t end = i;
        while (end < w->row_buf.len && end - i < 8 && w->row_meta.data[end] == 0 &&
               (w->row_buf.data[end] == '>' || w->row_buf.data[end] == ' '))
            end++;
        return (int)lead_spaces + (int)(end - i);
    }
    if ((c == '*' || c == '-' || c == '+') && i + 1 < w->row_buf.len &&
        w->row_meta.data[i + 1] == 0 && w->row_buf.data[i + 1] == ' ')
        return (int)lead_spaces + 2;
    if (c >= '0' && c <= '9') {
        /* Ordered markers may contain the full CommonMark digit run. */
        size_t j = i + 1;
        while (j < w->row_buf.len && w->row_meta.data[j] == 0 && w->row_buf.data[j] >= '0' &&
               w->row_buf.data[j] <= '9')
            j++;
        if (j > i && j + 1 < w->row_buf.len && w->row_meta.data[j] == 0 &&
            (w->row_buf.data[j] == '.' || w->row_buf.data[j] == ')') &&
            w->row_meta.data[j + 1] == 0 && w->row_buf.data[j + 1] == ' ')
            return (int)lead_spaces + (int)(j - i) + 2; /* spaces + digits + delim + space */
    }
    /* Without a marker, retain only the line's leading indent. */
    return (int)lead_spaces;
}

static void lock_indent(struct md_wrap *w, const struct md_wrap_context *ctx)
{
    if (!w->indent_locked) {
        w->indent_cells = compute_indent_cells(w, ctx);
        w->indent_locked = 1;
    }
}

/* The configured width normally avoids the terminal's autowrap edge. If the indent already consumes
 * it, autowrap is unavoidable; allow enough content to prevent continuation rows from advancing one
 * column at a time. */
static int current_row_budget(const struct md_wrap *w)
{
    if (w->indent_cells <= 0 || w->indent_cells < w->width)
        return w->width;
    return w->indent_cells + WRAP_MIN_CONTENT;
}

static void wrap_emit_indent(const struct md_wrap_context *ctx, int n)
{
    if (n <= 0)
        return;
    /* Indent is terminal-only; replay buffers hold content after it. */
    static const char SPACES[] = "                                ";
    while (n > 0) {
        int k = n > 32 ? 32 : n;
        ctx->emit(SPACES, (size_t)k, 0, ctx->user);
        n -= k;
    }
}

/* Eager post-break SGRs changed terminal state; restore the snapshot before replay, and before
 * the indent so an open underline cannot paint its blank cells. In unstyled mode, emitting a closer
 * would clobber the caller. */
static void restore_snapshot_styles(const struct md_wrap *w, const struct md_wrap_context *ctx)
{
    if (!ctx->styled)
        return;
    /* SGR 22 closes dim and bold alike, so bold reopens after it. */
    int bold_now = ctx->in_bold && !ctx->in_dim;
    const struct {
        int now, snap;
        const char *open, *close;
    } styles[] = {
        {bold_now, w->snap_in_bold, ANSI_BOLD, ANSI_BOLD_OFF},
        {ctx->in_italic, w->snap_in_italic, ANSI_ITALIC, ANSI_ITALIC_OFF},
        {ctx->in_inline_code, w->snap_in_inline_code, theme_open(THEME_CODE_INLINE),
         theme_close(THEME_CODE_INLINE)},
        {ctx->in_link, w->snap_in_link, theme_open(THEME_LINK), theme_close(THEME_LINK)},
    };
    size_t count = sizeof(styles) / sizeof(styles[0]);
    int closed = 0;
    if (ctx->in_dim) {
        ctx->emit(ANSI_BOLD_OFF, strlen(ANSI_BOLD_OFF), 1, ctx->user);
        closed = 1;
    }
    for (size_t i = 0; i < count; i++) {
        if (styles[i].now && !styles[i].snap) {
            ctx->emit(styles[i].close, strlen(styles[i].close), 1, ctx->user);
            closed = 1;
        }
    }
    /* Replay reopens the hyperlink with the word. */
    if (ctx->in_link && !w->snap_in_link)
        ctx->emit(ANSI_HYPERLINK_END, strlen(ANSI_HYPERLINK_END), 1, ctx->user);
    /* Closers can reset the heading's bold or color, so restore it before reopening spans. */
    if (closed && ctx->in_heading)
        ctx->emit(theme_open(THEME_HEADING), strlen(theme_open(THEME_HEADING)), 1, ctx->user);
    for (size_t i = 0; i < count; i++) {
        if (!styles[i].now && styles[i].snap)
            ctx->emit(styles[i].open, strlen(styles[i].open), 1, ctx->user);
    }
}

/* Erase the eagerly emitted partial word, start a continuation row, and replay it from the shadow
 * buffer without the break-space. */
static void wrap_break(struct md_wrap *w, const struct md_wrap_context *ctx)
{
    lock_indent(w, ctx);
    /* col is before the new codepoint; last_break_col is after the space. */
    int erase_cells = (w->col - w->last_break_col) + 1;
    if (erase_cells > 0) {
        char esc[16];
        int len = snprintf(esc, sizeof(esc), "\x1b[%dD", erase_cells);
        ctx->emit(esc, (size_t)len, 1, ctx->user);
        ctx->emit(ANSI_ERASE_LINE, sizeof(ANSI_ERASE_LINE) - 1, 1, ctx->user);
    }
    ctx->emit("\n", 1, 0, ctx->user);
    restore_snapshot_styles(w, ctx);
    wrap_emit_indent(ctx, w->indent_cells);
    /* Skip the break-space and replay content with interleaved escapes. */
    size_t shift = (size_t)w->last_break_byte + 1;
    if (shift > w->row_buf.len)
        shift = w->row_buf.len;
    if (shift < w->row_buf.len)
        wrap_flush_range(w, ctx, shift, w->row_buf.len);
    size_t new_len = w->row_buf.len - shift;
    memmove(w->row_buf.data, w->row_buf.data + shift, new_len);
    memmove(w->row_meta.data, w->row_meta.data + shift, new_len);
    w->row_buf.len = new_len;
    w->row_meta.len = new_len;
    w->col = w->indent_cells + (w->col - w->last_break_col);
    w->last_break_byte = -1;
    w->last_break_col = 0;
    /* A replay past the edge wraps where the column is not tracked. */
    w->row_flow = w->edge_cols > 0 && w->col > w->edge_cols ? MD_WRAP_ROW_UNKNOWN : MD_WRAP_ROW_OWN;
}

/* A hard newline absorbs a pending edge wrap instead of doubling the break. */
static void wrap_hard_newline(struct md_wrap *w, const struct md_wrap_context *ctx)
{
    w->pending_wrap = 0;
    ctx->emit("\n", 1, 0, ctx->user);
    md_wrap_row_reset(w);
}

/* Track the terminal's autowrap: past the edge, output continues on the next row, where a wide
 * character that would straddle the edge moves whole. The erase cannot reach a break-space left on
 * an earlier row. */
static void advance_col(struct md_wrap *w, int cells)
{
    if (w->edge_cols > 0 && w->col + cells > w->edge_cols) {
        w->col = cells;
        w->last_break_byte = -1;
        w->last_break_col = 0;
        if (w->row_flow == MD_WRAP_ROW_OWN)
            w->row_flow = MD_WRAP_ROW_AUTOWRAPPED;
    } else {
        w->col += cells;
    }
}

/* An overflowing edge-space is dropped and defers its newline. Mid-word overflow erases and replays
 * at the latest prior space. Unbroken words are intentionally left to terminal autowrap. */
static void wrap_consume_codepoint(struct md_wrap *w, const struct md_wrap_context *ctx,
                                   const char *out, size_t n, int cells)
{
    /* CR belongs to CRLF; emitting it could prematurely commit an edge wrap. */
    if (n == 1 && out[0] == '\r')
        return;
    /* Drop spaces straddling a deferred edge wrap; only visible content commits it, while a hard
     * newline absorbs it. */
    if (n == 1 && out[0] == ' ' && w->pending_wrap)
        return;
    md_wrap_commit_pending(w, ctx);
    if (cells == 0) {
        /* Keep combining marks with the prior glyph during replay. */
        wrap_append(w, ctx, out, n, 0);
        return;
    }
    int budget = current_row_budget(w);
    int is_break_space = n == 1 && out[0] == ' ' && !w->hold_breaks;
    /* Leading spaces cannot become edge-wrap candidates. A row whose column is unknown ends at its
     * next break-space. */
    if (is_break_space && w->row_has_content &&
        (w->col + cells > budget || w->row_flow == MD_WRAP_ROW_UNKNOWN)) {
        /* The row may hold no break-space yet, so detect the indent the deferred wrap uses. */
        lock_indent(w, ctx);
        w->pending_wrap = 1;
        return;
    }
    /* Mid-word overflow: wrap at the last break-space. */
    if (!is_break_space && w->col + cells > budget && w->last_break_byte >= 0)
        wrap_break(w, ctx);
    wrap_append(w, ctx, out, n, 0);
    advance_col(w, cells);
    if (is_break_space) {
        /* A break before any content would create an empty row without progress. */
        if (w->row_has_content) {
            size_t new_break = w->row_buf.len - 1;
            /* Detect indent before trimming the original line prefix. */
            if (w->last_break_byte < 0)
                lock_indent(w, ctx);
            /* Retain only the break-space and later bytes needed for replay. */
            size_t shift = new_break;
            if (shift > 0) {
                size_t new_len = w->row_buf.len - shift;
                memmove(w->row_buf.data, w->row_buf.data + shift, new_len);
                memmove(w->row_meta.data, w->row_meta.data + shift, new_len);
                w->row_buf.len = new_len;
                w->row_meta.len = new_len;
                new_break -= shift;
            }
            w->last_break_byte = (int)new_break;
            w->last_break_col = w->col;
            /* Later eager SGRs may require rewinding to this snapshot. */
            w->snap_in_bold = ctx->in_bold;
            w->snap_in_italic = ctx->in_italic;
            w->snap_in_inline_code = ctx->in_inline_code;
            w->snap_in_link = ctx->in_link;
        }
    } else if (out[0] != '>' || w->row_has_content) {
        w->row_has_content = 1;
    }
}

/* Drain partial UTF-8 before a newline or raw run to preserve byte order. */
static void wrap_drain_cell_stream(struct md_wrap *w, const struct md_wrap_context *ctx)
{
    const char *out;
    size_t out_n;
    int cells;
    if (utf8_cell_stream_flush(&w->cell_stream, &out, &out_n, &cells))
        wrap_consume_codepoint(w, ctx, out, out_n, cells);
}

int md_wrap_width(const struct md_wrap *w)
{
    return w->width;
}

int md_wrap_edge_cols(const struct md_wrap *w)
{
    return w->edge_cols;
}

void md_wrap_set_edge_cols(struct md_wrap *w, int edge_cols)
{
    /* A resize reflows rows the terminal wrapped, moving the cursor out of the erase's reach. */
    if (edge_cols != w->edge_cols && w->row_flow == MD_WRAP_ROW_AUTOWRAPPED) {
        w->row_flow = MD_WRAP_ROW_UNKNOWN;
        w->last_break_byte = -1;
        w->last_break_col = 0;
    }
    w->edge_cols = edge_cols;
}

static void emit_text_chunk(struct md_wrap *w, const struct md_wrap_context *ctx, const char *s,
                            size_t n, int verbatim)
{
    if (w->width <= 0 || verbatim) {
        ctx->emit(s, n, 0, ctx->user);
        return;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char b = (unsigned char)s[i];
        if (b == '\n') {
            wrap_drain_cell_stream(w, ctx);
            wrap_hard_newline(w, ctx);
            continue;
        }
        const char *out;
        size_t out_n;
        int cells;
        if (utf8_cell_stream_feed(&w->cell_stream, b, &out, &out_n, &cells))
            wrap_consume_codepoint(w, ctx, out, out_n, cells);
    }
}

void md_wrap_emit_text(struct md_wrap *w, const struct md_wrap_context *ctx, const char *s,
                       size_t n, int verbatim)
{
    /* Multiple eager break-spaces can overshoot the budget, so wrapped prose collapses a tab to one
     * space; verbatim output preserves it as four. */
    int bypass = w->width <= 0 || verbatim;
    const char *tab_sub = bypass ? "    " : " ";
    size_t tab_sub_len = bypass ? 4 : 1;
    size_t start = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\t') {
            if (i > start)
                emit_text_chunk(w, ctx, s + start, i - start, verbatim);
            emit_text_chunk(w, ctx, tab_sub, tab_sub_len, verbatim);
            start = i + 1;
        }
    }
    if (start < n)
        emit_text_chunk(w, ctx, s + start, n - start, verbatim);
}

void md_wrap_emit_raw(struct md_wrap *w, const struct md_wrap_context *ctx, const char *s, size_t n,
                      int verbatim)
{
    if (w->width <= 0 || verbatim) {
        if (w->width > 0)
            wrap_drain_cell_stream(w, ctx);
        ctx->emit(s, n, 1, ctx->user);
        return;
    }
    wrap_drain_cell_stream(w, ctx);
    wrap_append(w, ctx, s, n, 1);
}

/* Where an unbreakable run goes; see md_wrap_start_run(). */
enum run_place {
    RUN_IN_PLACE,   /* left to ordinary wrapping */
    RUN_PAST_WIDTH, /* whole on this row, past the width */
    RUN_OWN_ROW,    /* whole only on a continuation row of its own */
    RUN_SPLIT_HERE, /* too long for any row, so it goes on from here */
    RUN_SPLIT_NEXT, /* too long for any row, with room here for only a stub */
};

static enum run_place place_run(struct md_wrap *w, const struct md_wrap_context *ctx, int run_cells)
{
    wrap_drain_cell_stream(w, ctx);
    /* An owed wrap starts the run on a fresh row, and an empty row holds nothing to keep. */
    int fresh = w->pending_wrap || !w->row_has_content;
    if (!fresh)
        lock_indent(w, ctx);
    int budget = current_row_budget(w);
    /* The width keeps prose readable, which a run too wide for it gains nothing from. */
    int edge = w->edge_cols > 0 ? w->edge_cols : budget;
    if (fresh) {
        int start = w->pending_wrap ? w->indent_cells : w->col;
        return start + run_cells <= edge ? RUN_IN_PLACE : RUN_SPLIT_HERE;
    }
    if (w->col + run_cells <= budget)
        return RUN_IN_PLACE;
    /* Wrapping as a word moves the text abutting the run with it, from the last break-space;
     * without one, the run starts a row of its own instead. */
    int can_wrap = w->last_break_byte >= 0;
    enum run_place as_word = can_wrap ? RUN_IN_PLACE : RUN_OWN_ROW;
    int word_cells = run_cells + (can_wrap ? w->col - w->last_break_col : 0);
    if (word_cells <= budget - w->indent_cells)
        return as_word;
    int stub = budget - w->col < RUN_MIN_START_CELLS;
    if (!stub && w->col + run_cells <= edge)
        return RUN_PAST_WIDTH;
    if (word_cells <= edge - w->indent_cells)
        return as_word;
    if (run_cells <= edge - w->indent_cells)
        return RUN_OWN_ROW;
    if (!stub && edge - w->col >= RUN_MIN_START_CELLS)
        return RUN_SPLIT_HERE;
    /* An opening parenthesis or quote belongs with the URL, not the preceding prose. */
    if (can_wrap && w->col == w->last_break_col + 1) {
        size_t i = (size_t)w->last_break_byte + 1;
        while (i < w->row_buf.len && w->row_meta.data[i])
            i++;
        if (i < w->row_buf.len && strchr("(\"'", w->row_buf.data[i]))
            return RUN_IN_PLACE;
    }
    return RUN_SPLIT_NEXT;
}

void md_wrap_start_run(struct md_wrap *w, const struct md_wrap_context *ctx, int run_cells)
{
    if (w->width <= 0)
        return;
    switch (place_run(w, ctx, run_cells)) {
    case RUN_IN_PLACE:
        break;
    case RUN_PAST_WIDTH:
    case RUN_SPLIT_HERE:
        /* Without a break-space, nothing before the run moves with it. */
        w->last_break_byte = -1;
        w->last_break_col = 0;
        break;
    case RUN_OWN_ROW:
    case RUN_SPLIT_NEXT:
        w->pending_wrap = 1;
        md_wrap_commit_pending(w, ctx);
        break;
    }
}

void md_wrap_keep_row(struct md_wrap *w)
{
    w->last_break_byte = -1;
    w->last_break_col = 0;
}

int md_wrap_run_fits(struct md_wrap *w, const struct md_wrap_context *ctx, int run_cells,
                     int keep_prefix)
{
    if (w->width <= 0)
        return 1;
    wrap_drain_cell_stream(w, ctx);
    if (w->row_has_content)
        lock_indent(w, ctx);
    int budget = current_row_budget(w);
    if (w->edge_cols > 0 && w->edge_cols < budget)
        budget = w->edge_cols;
    if (!w->pending_wrap &&
        (!w->row_has_content || (keep_prefix && keep_prefix <= budget - w->col)))
        return run_cells <= budget - w->col;
    return run_cells <= budget - w->indent_cells;
}

void md_wrap_hold_breaks(struct md_wrap *w, int hold)
{
    w->hold_breaks = hold;
}

void md_wrap_flush(struct md_wrap *w, const struct md_wrap_context *ctx)
{
    if (w->width <= 0)
        return;
    wrap_drain_cell_stream(w, ctx);
    /* The stream's last row is complete and the caller owns its newline, so a deferred edge
     * wrap is resolved rather than carried into the next stream's first row. */
    w->pending_wrap = 0;
    md_wrap_row_reset(w);
}
