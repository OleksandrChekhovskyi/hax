/* SPDX-License-Identifier: MIT */
#include <stdlib.h>
#include <string.h>

#include "buf.h"
#include "harness.h"
#include "render/markdown_wrap.h"
#include "system/locale.h"
#include "terminal/ansi.h"

#define BLD    ANSI_BOLD
#define DIM    ANSI_DIM
#define OFF    ANSI_BOLD_OFF
#define ERASE  ANSI_ERASE_LINE
#define CUB(n) "\x1b[" #n "D"

struct capture {
    struct buf text;
    struct buf raw;
    struct buf wire;
    int calls;
};

static void capture_emit(const char *bytes, size_t n, int is_raw, void *user)
{
    struct capture *c = user;
    buf_append(is_raw ? &c->raw : &c->text, bytes, n);
    buf_append(&c->wire, bytes, n);
    c->calls++;
}

static const char *buf_string(const struct buf *b)
{
    return b->data ? b->data : "";
}

static void setup(struct md_wrap *w, struct md_wrap_context *ctx, struct capture *c, int width)
{
    memset(w, 0, sizeof(*w));
    memset(c, 0, sizeof(*c));
    md_wrap_reset(w, width, 0);
    *ctx = (struct md_wrap_context){
        .emit = capture_emit,
        .user = c,
        .styled = 1,
    };
}

static void capture_reset(struct capture *c)
{
    buf_reset(&c->text);
    buf_reset(&c->raw);
    buf_reset(&c->wire);
    c->calls = 0;
}

static void teardown(struct md_wrap *w, struct capture *c)
{
    md_wrap_free(w);
    buf_free(&c->text);
    buf_free(&c->raw);
    buf_free(&c->wire);
}

static void emit_text(struct md_wrap *w, const struct md_wrap_context *ctx, const char *s)
{
    md_wrap_emit_text(w, ctx, s, strlen(s), 0);
}

static void emit_raw(struct md_wrap *w, const struct md_wrap_context *ctx, const char *s)
{
    md_wrap_emit_raw(w, ctx, s, strlen(s), 0);
}

static void test_text_emits_eagerly(void)
{
    struct md_wrap w;
    struct md_wrap_context ctx;
    struct capture c;
    setup(&w, &ctx, &c, 100);

    /* Streaming output must not wait for a later word or final flush. */
    emit_text(&w, &ctx, "alpha ");
    EXPECT_STR_EQ(buf_string(&c.wire), "alpha ");
    EXPECT(c.calls == 6);
    emit_text(&w, &ctx, "beta");
    EXPECT_STR_EQ(buf_string(&c.wire), "alpha beta");
    EXPECT(c.calls == 10);
    md_wrap_flush(&w, &ctx);
    EXPECT(c.calls == 10);

    teardown(&w, &c);
}

static void test_retroactive_break_wire_and_kinds(void)
{
    struct md_wrap w;
    struct md_wrap_context ctx;
    struct capture c;
    setup(&w, &ctx, &c, 10);

    /* Retro-wrap controls are raw; replayed text and the newline remain content. */
    emit_text(&w, &ctx, "abc def ghi");
    md_wrap_flush(&w, &ctx);

    EXPECT_STR_EQ(buf_string(&c.wire), "abc def gh" CUB(3) ERASE "\nghi");
    EXPECT_STR_EQ(buf_string(&c.text), "abc def gh\nghi");
    EXPECT_STR_EQ(buf_string(&c.raw), CUB(3) ERASE);

    teardown(&w, &c);
}

static void test_tab_policies(void)
{
    struct md_wrap w;
    struct md_wrap_context ctx;
    struct capture c;
    setup(&w, &ctx, &c, 4);

    /* Wrapped tabs collapse to one break-space; verbatim tabs preserve four. */
    emit_text(&w, &ctx, "ab\tcd");
    md_wrap_flush(&w, &ctx);
    EXPECT_STR_EQ(buf_string(&c.wire), "ab c" CUB(2) ERASE "\ncd");

    capture_reset(&c);
    md_wrap_reset(&w, 4, 0);
    md_wrap_emit_text(&w, &ctx, "ab\tcd", 5, 1);
    EXPECT_STR_EQ(buf_string(&c.wire), "ab    cd");

    capture_reset(&c);
    md_wrap_reset(&w, 0, 0);
    emit_text(&w, &ctx, "ab\tcd");
    EXPECT_STR_EQ(buf_string(&c.wire), "ab    cd");

    teardown(&w, &c);
}

static void test_partial_utf8_drains_before_boundaries(void)
{
    struct md_wrap w;
    struct md_wrap_context ctx;
    struct capture c;
    setup(&w, &ctx, &c, 80);

    /* An incomplete codepoint must stay before the newline or raw run that follows. */
    md_wrap_emit_text(&w, &ctx, "A\xC3", 2, 0);
    emit_text(&w, &ctx, "\nX");
    EXPECT_STR_EQ(buf_string(&c.wire), "A\xC3\nX");

    capture_reset(&c);
    md_wrap_reset(&w, 80, 0);
    md_wrap_emit_text(&w, &ctx, "A\xC3", 2, 0);
    emit_raw(&w, &ctx, BLD);
    EXPECT_STR_EQ(buf_string(&c.wire), "A\xC3" BLD);
    EXPECT_STR_EQ(buf_string(&c.text), "A\xC3");
    EXPECT_STR_EQ(buf_string(&c.raw), BLD);

    teardown(&w, &c);
}

static void test_split_multibyte_counts_cells(void)
{
    struct md_wrap w;
    struct md_wrap_context ctx;
    struct capture c;
    setup(&w, &ctx, &c, 8);

    /* Feed boundaries inside UTF-8 must not change cell counts or break placement. */
    md_wrap_emit_text(&w, &ctx, "h\xC3", 2, 0);
    const char *tail = "\xA9llo w\xC3\xB6rld";
    md_wrap_emit_text(&w, &ctx, tail, strlen(tail), 0);
    md_wrap_flush(&w, &ctx);

    EXPECT_STR_EQ(buf_string(&c.wire), "h\xC3\xA9llo w\xC3\xB6" CUB(3) ERASE "\nw\xC3\xB6rld");

    teardown(&w, &c);
}

static void test_pending_edge_wrap(void)
{
    struct md_wrap w;
    struct md_wrap_context ctx;
    struct capture c;
    setup(&w, &ctx, &c, 7);

    /* Edge-spaces stay off the wire; direct block output commits the deferred wrap. */
    emit_text(&w, &ctx, "foo bar  ");
    EXPECT_STR_EQ(buf_string(&c.wire), "foo bar");
    md_wrap_commit_pending(&w, &ctx);
    EXPECT_STR_EQ(buf_string(&c.wire), "foo bar\n");

    teardown(&w, &c);
}

static void test_hard_newline_absorbs_pending(void)
{
    struct md_wrap w;
    struct md_wrap_context ctx;
    struct capture c;
    setup(&w, &ctx, &c, 5);

    /* A source newline absorbs an edge wrap so CRLF cannot create a blank row. */
    emit_text(&w, &ctx, "aaaaa  \r\nbar");
    md_wrap_flush(&w, &ctx);
    EXPECT_STR_EQ(buf_string(&c.wire), "aaaaa\nbar");
    EXPECT_STR_EQ(buf_string(&c.raw), "");

    teardown(&w, &c);
}

static void test_raw_does_not_commit_pending(void)
{
    struct md_wrap w;
    struct md_wrap_context ctx;
    struct capture c;
    setup(&w, &ctx, &c, 7);

    /* Zero-width SGR must not strand a deferred newline on an empty row. */
    emit_text(&w, &ctx, "foo bar ");
    emit_raw(&w, &ctx, BLD);
    ctx.in_bold = 1;
    emit_text(&w, &ctx, "baz");
    emit_raw(&w, &ctx, OFF);
    ctx.in_bold = 0;
    md_wrap_flush(&w, &ctx);

    EXPECT_STR_EQ(buf_string(&c.wire), "foo bar" BLD "\nbaz" OFF);

    teardown(&w, &c);
}

static void test_list_marker_sets_hanging_indent(void)
{
    struct md_wrap w;
    struct md_wrap_context ctx;
    struct capture c;
    setup(&w, &ctx, &c, 15);

    /* Continuation rows align under list content rather than the marker. */
    emit_text(&w, &ctx, "* alpha beta gamma");
    md_wrap_flush(&w, &ctx);

    EXPECT_STR_EQ(buf_string(&c.wire), "* alpha beta ga" CUB(3) ERASE "\n  gamma");

    teardown(&w, &c);
}

static void test_quote_marker_sets_hanging_indent(void)
{
    struct md_wrap w;
    struct md_wrap_context ctx;
    struct capture c;
    setup(&w, &ctx, &c, 12);

    emit_text(&w, &ctx, "> > alpha beta");
    md_wrap_flush(&w, &ctx);

    EXPECT_STR_EQ(buf_string(&c.wire), "> > alpha be" CUB(3) ERASE "\n    beta");

    /* A first word that fills the row defers its wrap before any break-space sets the indent. */
    capture_reset(&c);
    md_wrap_reset(&w, 12, 0);
    emit_text(&w, &ctx, "> abcdefghij beta");
    md_wrap_flush(&w, &ctx);

    EXPECT_STR_EQ(buf_string(&c.wire), "> abcdefghij\n  beta");

    /* A prefix wider than the cap keeps room for text on continuation rows. */
    capture_reset(&c);
    md_wrap_reset(&w, 12, 0);
    emit_text(&w, &ctx, ">          ab cd");
    md_wrap_flush(&w, &ctx);

    EXPECT_STR_EQ(buf_string(&c.wire), ">          ab\n        cd");

    teardown(&w, &c);
}

static void test_replay_restores_style_snapshot(void)
{
    struct md_wrap w;
    struct md_wrap_context ctx;
    struct capture c;
    setup(&w, &ctx, &c, 8);

    /* Replay must restore style at the break, not the later eagerly emitted state. */
    emit_raw(&w, &ctx, BLD);
    ctx.in_bold = 1;
    emit_text(&w, &ctx, "foo bar");
    emit_raw(&w, &ctx, OFF);
    ctx.in_bold = 0;
    emit_text(&w, &ctx, "baz");
    md_wrap_flush(&w, &ctx);

    EXPECT_STR_EQ(buf_string(&c.wire), BLD "foo bar" OFF "b" CUB(5) ERASE "\n" BLD "bar" OFF "baz");

    teardown(&w, &c);
}

static void test_replay_restores_heading_after_closer(void)
{
    struct md_wrap w;
    struct md_wrap_context ctx;
    struct capture c;
    setup(&w, &ctx, &c, 8);

    /* The closer that rewinds bold also ends the heading's own bold. */
    ctx.in_heading = 1;
    emit_raw(&w, &ctx, BLD);
    emit_text(&w, &ctx, "foo (");
    emit_raw(&w, &ctx, BLD);
    ctx.in_bold = 1;
    emit_text(&w, &ctx, "barbaz");
    md_wrap_flush(&w, &ctx);

    EXPECT_STR_EQ(buf_string(&c.wire),
                  BLD "foo (" BLD "bar" CUB(5) ERASE "\n" OFF BLD "(" BLD "barbaz");

    teardown(&w, &c);
}

static void test_replay_ends_dim(void)
{
    struct md_wrap w;
    struct md_wrap_context ctx;
    struct capture c;
    setup(&w, &ctx, &c, 8);

    /* The dim run moves with the word but must not dim the text replayed before it; its closer
     * also ends the enclosing bold, which comes back. */
    emit_raw(&w, &ctx, BLD);
    ctx.in_bold = 1;
    emit_text(&w, &ctx, "foo bar");
    emit_raw(&w, &ctx, DIM);
    ctx.in_dim = 1;
    emit_text(&w, &ctx, "](");
    md_wrap_flush(&w, &ctx);

    EXPECT_STR_EQ(buf_string(&c.wire),
                  BLD "foo bar" DIM "]" CUB(5) ERASE "\n" OFF BLD "bar" DIM "](");

    teardown(&w, &c);
}

static void test_run_past_edge_continues_on_terminal_row(void)
{
    struct md_wrap w;
    struct md_wrap_context ctx;
    struct capture c;
    setup(&w, &ctx, &c, 10);

    /* Output that never autowraps leaves the cursor past the row, so the next space wraps. */
    emit_text(&w, &ctx, "aaaaaaaaaaaaaa bb cc dd");
    md_wrap_flush(&w, &ctx);
    EXPECT_STR_EQ(buf_string(&c.wire), "aaaaaaaaaaaaaa\nbb cc dd");

    /* The terminal autowraps the run's last two cells, and that row fills like any other. */
    capture_reset(&c);
    md_wrap_reset(&w, 10, 12);
    emit_text(&w, &ctx, "aaaaaaaaaaaaaa bb cc dd");
    md_wrap_flush(&w, &ctx);
    EXPECT_STR_EQ(buf_string(&c.wire), "aaaaaaaaaaaaaa bb cc d" CUB(2) ERASE "\ndd");

    /* A wide character that would straddle the edge moves to the next row whole. */
    capture_reset(&c);
    md_wrap_reset(&w, 10, 12);
    emit_text(&w, &ctx, "aaaaaaaaaaa\xe4\xb8\xad bb cc dd");
    md_wrap_flush(&w, &ctx);
    EXPECT_STR_EQ(buf_string(&c.wire), "aaaaaaaaaaa\xe4\xb8\xad bb cc d" CUB(2) ERASE "\ndd");

    /* A resize reflows the autowrapped row, so the row ends at its next space without an erase. */
    capture_reset(&c);
    md_wrap_reset(&w, 10, 12);
    emit_text(&w, &ctx, "aaaaaaaaaaaaaa bb");
    md_wrap_set_edge_cols(&w, 20);
    emit_text(&w, &ctx, "cccccc dd");
    md_wrap_flush(&w, &ctx);
    EXPECT_STR_EQ(buf_string(&c.wire), "aaaaaaaaaaaaaa bbcccccc\ndd");

    teardown(&w, &c);
}

static void test_start_run(void)
{
    struct md_wrap w;
    struct md_wrap_context ctx;
    struct capture c;
    setup(&w, &ctx, &c, 20);

    /* A run that fits on a continuation row wraps as a word. */
    md_wrap_reset(&w, 20, 21);
    emit_text(&w, &ctx, "* one two ");
    md_wrap_start_run(&w, &ctx, 16);
    emit_text(&w, &ctx, "xxxxxxxxxxxxxxxx");
    md_wrap_flush(&w, &ctx);
    EXPECT_STR_EQ(buf_string(&c.wire), "* one two xxxxxxxxxx" CUB(11) ERASE "\n  xxxxxxxxxxxxxxxx");

    /* A run that fits on a continuation row only without its abutting word starts that row. */
    capture_reset(&c);
    md_wrap_reset(&w, 20, 21);
    emit_text(&w, &ctx, "* one two");
    md_wrap_start_run(&w, &ctx, 18);
    emit_text(&w, &ctx, "xxxxxxxxxxxxxxxxxx");
    md_wrap_flush(&w, &ctx);
    EXPECT_STR_EQ(buf_string(&c.wire), "* one two\n  xxxxxxxxxxxxxxxxxx");

    /* So does one that fits there with its abutting word, but has no break-space to wrap at. */
    capture_reset(&c);
    md_wrap_reset(&w, 20, 21);
    emit_text(&w, &ctx, "abcdefgh");
    md_wrap_start_run(&w, &ctx, 15);
    emit_text(&w, &ctx, "xxxxxxxxxxxxxxx");
    md_wrap_flush(&w, &ctx);
    EXPECT_STR_EQ(buf_string(&c.wire), "abcdefgh\nxxxxxxxxxxxxxxx");

    /* A run too long for any row goes on from where it is. */
    capture_reset(&c);
    md_wrap_reset(&w, 20, 21);
    emit_text(&w, &ctx, "* one two");
    md_wrap_start_run(&w, &ctx, 20);
    emit_text(&w, &ctx, "xxxxxxxxxxxxxxxxxxxx");
    md_wrap_flush(&w, &ctx);
    EXPECT_STR_EQ(buf_string(&c.wire), "* one twoxxxxxxxxxxxxxxxxxxxx");

    /* Too little room before the edge for more than a stub starts a continuation row. */
    capture_reset(&c);
    md_wrap_reset(&w, 20, 21);
    emit_text(&w, &ctx, "* one two three");
    md_wrap_start_run(&w, &ctx, 30);
    emit_text(&w, &ctx, "xxx");
    md_wrap_flush(&w, &ctx);
    EXPECT_STR_EQ(buf_string(&c.wire), "* one two three\n  xxx");

    /* On a terminal wider than the width, a run too wide for the width stays whole past it: on
     * this row where it fits... */
    capture_reset(&c);
    md_wrap_reset(&w, 20, 40);
    emit_text(&w, &ctx, "* one two ");
    md_wrap_start_run(&w, &ctx, 25);
    emit_text(&w, &ctx, "xxxxxxxxxxxxxxxxxxxxxxxxx");
    md_wrap_flush(&w, &ctx);
    EXPECT_STR_EQ(buf_string(&c.wire), "* one two xxxxxxxxxxxxxxxxxxxxxxxxx");

    /* ...else on a continuation row. */
    capture_reset(&c);
    md_wrap_reset(&w, 20, 40);
    emit_text(&w, &ctx, "* one two three ");
    md_wrap_start_run(&w, &ctx, 30);
    emit_text(&w, &ctx, "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxx");
    md_wrap_flush(&w, &ctx);
    EXPECT_STR_EQ(buf_string(&c.wire),
                  "* one two three xxxx" CUB(5) ERASE "\n  xxxxxxxxxxxxxxxxxxxxxxxxxxxxxx");

    /* A parenthesized URL takes the opener with it even when it needs several rows. */
    capture_reset(&c);
    md_wrap_reset(&w, 20, 30);
    emit_text(&w, &ctx, "more details (");
    emit_raw(&w, &ctx, BLD);
    ctx.in_bold = 1;
    md_wrap_start_run(&w, &ctx, 32);
    emit_text(&w, &ctx, "https://example.org/a/long/path/");
    emit_raw(&w, &ctx, OFF);
    ctx.in_bold = 0;
    emit_text(&w, &ctx, ").");
    md_wrap_flush(&w, &ctx);
    EXPECT_STR_EQ(buf_string(&c.wire), "more details (" BLD "https:" CUB(8) ERASE
                  "\n" OFF "(" BLD "https://example.org/a/long/path/" OFF ").");

    capture_reset(&c);
    md_wrap_reset(&w, 20, 30);
    emit_text(&w, &ctx, "more details \"");
    md_wrap_start_run(&w, &ctx, 32);
    emit_text(&w, &ctx, "https://example.org/a/long/path/\".");
    md_wrap_flush(&w, &ctx);
    EXPECT_STR_EQ(buf_string(&c.text),
                  "more details \"https:\n\"https://example.org/a/long/path/\".");

    /* The readable margin, not the terminal edge, determines whether only a stub fits. */
    capture_reset(&c);
    md_wrap_reset(&w, 20, 60);
    emit_text(&w, &ctx, "* one two three");
    md_wrap_keep_row(&w);
    md_wrap_start_run(&w, &ctx, 25);
    emit_text(&w, &ctx, "xxxxxxxxxxxxxxxxxxxxxxxxx");
    md_wrap_flush(&w, &ctx);
    EXPECT_STR_EQ(buf_string(&c.wire), "* one two three\n  xxxxxxxxxxxxxxxxxxxxxxxxx");

    teardown(&w, &c);
}

static void test_run_fits(void)
{
    struct md_wrap w;
    struct md_wrap_context ctx;
    struct capture c;
    setup(&w, &ctx, &c, 20);
    md_wrap_reset(&w, 20, 21);

    emit_text(&w, &ctx, "* one two ");
    EXPECT(md_wrap_run_fits(&w, &ctx, 18, 0));
    EXPECT(!md_wrap_run_fits(&w, &ctx, 19, 0));
    EXPECT(!md_wrap_run_fits(&w, &ctx, 30, 0));
    EXPECT(!md_wrap_run_fits(&w, &ctx, 18, 10));
    EXPECT(md_wrap_run_fits(&w, &ctx, 18, 11));

    teardown(&w, &c);
}

static void test_hold_breaks_keeps_run_whole(void)
{
    struct md_wrap w;
    struct md_wrap_context ctx;
    struct capture c;
    setup(&w, &ctx, &c, 20);

    /* Held spaces are glyphs, so the wrap takes the whole run back to the space before it. */
    emit_text(&w, &ctx, "one two three ");
    md_wrap_hold_breaks(&w, 1);
    emit_text(&w, &ctx, "[a b c]");
    md_wrap_hold_breaks(&w, 0);
    emit_text(&w, &ctx, " d");
    md_wrap_flush(&w, &ctx);
    EXPECT_STR_EQ(buf_string(&c.wire), "one two three [a b c" CUB(7) ERASE "\n[a b c] d");

    teardown(&w, &c);
}

int main(void)
{
    locale_init_utf8();

    test_text_emits_eagerly();
    test_retroactive_break_wire_and_kinds();
    test_tab_policies();
    test_partial_utf8_drains_before_boundaries();
    test_split_multibyte_counts_cells();
    test_pending_edge_wrap();
    test_hard_newline_absorbs_pending();
    test_raw_does_not_commit_pending();
    test_list_marker_sets_hanging_indent();
    test_quote_marker_sets_hanging_indent();
    test_run_past_edge_continues_on_terminal_row();
    test_start_run();
    test_run_fits();
    test_hold_breaks_keeps_run_whole();
    test_replay_restores_style_snapshot();
    test_replay_restores_heading_after_closer();
    test_replay_ends_dim();

    T_REPORT();
}
