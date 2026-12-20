/* SPDX-License-Identifier: MIT */
#ifndef HAX_RENDER_MARKDOWN_H
#define HAX_RENDER_MARKDOWN_H

#include <stddef.h>

/* Streaming terminal renderer for the Markdown that model replies and documents commonly use,
 * not a full CommonMark implementation: emphasis, escapes, code, headings, lists, thematic breaks,
 * and leading-pipe GFM tables, which reflow to label/value records when too wide. Prose newlines
 * become spaces unless a hard break or block boundary keeps them.
 *
 * Parser and style state span feeds, with ambiguous suffixes deferred until more input arrives.
 * Call md_flush at end of turn and md_reset before the next turn. */

/* is_raw distinguishes zero-width ANSI escapes from visible content. Consumers must not let raw
 * bytes alter pending-newline or other display-width bookkeeping. */
typedef void (*md_emit_fn)(const char *bytes, size_t n, int is_raw, void *user);

struct md_renderer;

/* Return display_width(), capped one column before the terminal's physical edge. The spare
 * column prevents deferred autowrap from breaking retro-wrap cursor positioning. */
int md_cols(void);

/* Create a renderer for the given display width. <= 0 disables wrapping and table reflow.
 * Fenced code remains verbatim. edge_cols is the width at which the output's terminal autowraps,
 * or <= 0 for output that never does. */
struct md_renderer *md_new(md_emit_fn emit, void *user, int wrap_width, int edge_cols);

/* Reset for a new turn, discarding pending state, restoring defaults, and applying the widths. */
void md_reset(struct md_renderer *m, int wrap_width, int edge_cols);

/* Release the renderer without flushing pending output. Accepts NULL. */
void md_free(struct md_renderer *m);

/* Consume one input chunk, deferring ambiguous suffixes until a later feed or flush. */
void md_feed(struct md_renderer *m, const char *s, size_t n);

/* Finish the turn by resolving deferred input, closing styles, and emitting buffered output. */
void md_flush(struct md_renderer *m);

/* Enable or suppress SGR output without disabling wrapping or block parsing. A mode change flushes
 * deferred input under the old setting, then resets parser and wrap state; the caller owns any
 * ANSI_RESET at the seam. Styling is enabled by default. */
void md_set_styled(struct md_renderer *m, int on);

/* Apply edge_cols, as for md_new(), from the next output on, as after a resize. */
void md_set_edge_cols(struct md_renderer *m, int edge_cols);

/* Declare that the next md_feed holds all remaining input, so emphasis opens only where a closer
 * follows rather than eagerly. Survives md_reset. */
void md_set_whole_input(struct md_renderer *m);

/* True while a GFM table is buffered for whole-table layout and no rows are emitted. */
int md_in_table(const struct md_renderer *m);

#endif /* HAX_RENDER_MARKDOWN_H */
