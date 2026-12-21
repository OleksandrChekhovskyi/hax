/* SPDX-License-Identifier: MIT */
#ifndef HAX_RENDER_MARKDOWN_WRAP_H
#define HAX_RENDER_MARKDOWN_WRAP_H

#include <stddef.h>

#include "buf.h"
#include "text/utf8.h"

/* Whether the terminal's own autowrap has a hand in the current row. */
enum md_wrap_row_flow {
    MD_WRAP_ROW_OWN,         /* only this wrapper's breaks */
    MD_WRAP_ROW_AUTOWRAPPED, /* a run passed the edge and the terminal wrapped it */
    MD_WRAP_ROW_UNKNOWN,     /* the terminal wrapped it out of step: the column is unknown */
};

/* Private eager terminal wrapper for Markdown output. Visible bytes are emitted immediately while
 * the current row is shadowed for retroactive word wrapping. The parser supplies semantic style
 * state and selects wrapped or verbatim output. */
struct md_wrap {
    int width;
    int edge_cols; /* physical columns where the terminal autowraps; <= 0 when it never does */
    struct utf8_cell_stream cell_stream;
    struct buf row_buf;
    struct buf row_meta;
    int col; /* visible cells on the terminal row; raw escapes are zero-width */

    /* Most recent break-space: its row_buf offset and post-space cell column. */
    int last_break_byte;
    int last_break_col;

    /* Continuation indent is detected once, before replay drops the original line prefix, then
     * locked until a hard newline. */
    int indent_cells;
    int indent_locked;
    /* Leading spaces are not break candidates until content has arrived; leading quote markers
     * are not content, so the indent covers a nested prefix such as `> > `. */
    int row_has_content;
    enum md_wrap_row_flow row_flow;

    int hold_breaks;

    /* An edge-space cannot be emitted safely with delayed terminal autowrap. Defer its newline
     * until visible content commits it; a hard newline absorbs it. */
    int pending_wrap;

    /* Style at the break-space. Later eager SGRs may have changed terminal state before a
     * retroactive break erases and replays the partial word. */
    int snap_in_bold;
    int snap_in_italic;
    int snap_in_inline_code;
    int snap_in_link;
};

/* Refreshed before each operation so retro-wrap can restore semantic styles. */
struct md_wrap_context {
    void (*emit)(const char *bytes, size_t n, int is_raw, void *user);
    void *user;
    int styled;
    int in_heading;
    int in_bold;
    int in_italic;
    int in_inline_code;
    int in_link;
    /* Dim runs hold no break-space, so a snapshot never needs it. */
    int in_dim;
};

/* Reset for a new stream while retaining allocated buffers. */
void md_wrap_reset(struct md_wrap *w, int width, int edge_cols);
void md_wrap_free(struct md_wrap *w);
int md_wrap_width(const struct md_wrap *w);
int md_wrap_edge_cols(const struct md_wrap *w);
void md_wrap_set_edge_cols(struct md_wrap *w, int edge_cols);

/* Discard the row shadow after a caller emits complete lines directly. */
void md_wrap_row_reset(struct md_wrap *w);

/* Emit visible content with UTF-8 cell accounting and tab normalization. Verbatim output, used for
 * fenced code, bypasses wrapping. */
void md_wrap_emit_text(struct md_wrap *w, const struct md_wrap_context *ctx, const char *s,
                       size_t n, int verbatim);
/* Emit a counted zero-width raw run, retaining it only when replay may need it. */
void md_wrap_emit_raw(struct md_wrap *w, const struct md_wrap_context *ctx, const char *s, size_t n,
                      int verbatim);

/* Prepare for an unbreakable run. Overwide runs may use the terminal's extra columns, but start
 * a new row if only a stub would fit before the prose margin. */
void md_wrap_start_run(struct md_wrap *w, const struct md_wrap_context *ctx, int run_cells);

/* Keep the row's content so far in place: no later wrap moves any of it. */
void md_wrap_keep_row(struct md_wrap *w);

/* Whether a run fits within the prose width. If keep_prefix cells fit on the current row, prefer
 * keeping them there over moving the run whole. Pass zero for no such preference. */
int md_wrap_run_fits(struct md_wrap *w, const struct md_wrap_context *ctx, int run_cells,
                     int keep_prefix);

/* While held, spaces are not break opportunities. */
void md_wrap_hold_breaks(struct md_wrap *w, int hold);

/* Resolve an edge wrap before direct block output; a hard newline resolves it itself. */
void md_wrap_commit_pending(struct md_wrap *w, const struct md_wrap_context *ctx);
/* Drain partial UTF-8 and end the current row without adding a newline. The caller owns the
 * line terminator; the next emit starts a fresh row. */
void md_wrap_flush(struct md_wrap *w, const struct md_wrap_context *ctx);

#endif /* HAX_RENDER_MARKDOWN_WRAP_H */
