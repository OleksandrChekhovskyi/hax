/* SPDX-License-Identifier: MIT */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "buf.h"
#include "harness.h"
#include "xalloc.h"
#include "render/markdown.h"
#include "system/locale.h"
#include "terminal/ansi.h"
#include "terminal/width.h"

/* Building blocks for expected output. The SGR macros alias terminal/ansi.h; the rest are content
 * glyphs the renderer emits. */
#define DIM      ANSI_DIM           /* \x1b[2m */
#define OFF      ANSI_BOLD_OFF      /* \x1b[22m — SGR 22 closes bold AND dim */
#define BLD      ANSI_BOLD          /* \x1b[1m */
#define ITAL     ANSI_ITALIC        /* \x1b[3m */
#define ITAL_OFF ANSI_ITALIC_OFF    /* \x1b[23m */
#define CODE     ANSI_CYAN          /* \x1b[36m — inline code span */
#define CODE_OFF ANSI_FG_DEFAULT    /* \x1b[39m */
#define LNK      ANSI_UNDERLINE     /* \x1b[4m — bare URL (ansi theme) */
#define LNK_OFF  ANSI_UNDERLINE_OFF /* \x1b[24m */
#define URL(u)   LNK ANSI_HYPERLINK_OPEN u ANSI_STRING_TERMINATOR u ANSI_HYPERLINK_END LNK_OFF
#define ERASE    ANSI_ERASE_LINE         /* \x1b[K */
#define CUB(n)   "\x1b[" #n "D"          /* cursor back n columns (retro-wrap) */
#define BUL      DIM "\xe2\x80\xa2 " OFF /* dim "• " bullet */
#define EMD      "\xe2\x80\x94"          /* — em dash */
#define HRULE    DIM "--------" OFF      /* thematic break divider */
#define HL       "\xe2\x94\x80"          /* ─ table rule */
#define VB       "\xe2\x94\x82"          /* │ table column separator */
#define CR       "\xe2\x94\xbc"          /* ┼ table underline crossing */
#define TSEP     " " DIM VB OFF " "      /* dim " │ " column separator */

/* Collect output as one byte stream, so tests compare escapes and content together. */
static void capture(const char *bytes, size_t n, int is_raw, void *user)
{
    (void)is_raw;
    buf_append((struct buf *)user, bytes, n);
}

/* `text` / `raw` support direct assertions; `wire` preserves callback order and `kinds` tags each
 * corresponding byte (0 = content, 1 = raw). Keeping both views lets validation ignore callback
 * boundaries, which may split CSI. */
struct kind_capture {
    struct buf text;
    struct buf raw;
    struct buf wire;
    struct buf kinds;
};

/* Validate the reassembled stream: complete CSI sequences must be entirely raw, while every byte
 * outside them must be content. */
static int capture_kinds_valid(const struct kind_capture *c)
{
    if (c->wire.len != c->kinds.len)
        return 0;
    size_t i = 0;
    while (i < c->wire.len) {
        if (c->wire.data[i] != '\x1b') {
            if (c->kinds.data[i] != 0)
                return 0;
            i++;
            continue;
        }
        size_t start = i;
        if (i + 2 > c->wire.len || c->wire.data[i + 1] != '[')
            return 0;
        i += 2;
        /* CSI parameter/intermediate bytes precede one final byte. */
        while (i < c->wire.len && (unsigned char)c->wire.data[i] >= 0x20 &&
               (unsigned char)c->wire.data[i] <= 0x3f)
            i++;
        if (i >= c->wire.len || (unsigned char)c->wire.data[i] < 0x40 ||
            (unsigned char)c->wire.data[i] > 0x7e)
            return 0;
        i++;
        for (size_t j = start; j < i; j++)
            if (c->kinds.data[j] != 1)
                return 0;
    }
    return 1;
}

static void capture_kind(const char *bytes, size_t n, int is_raw, void *user)
{
    struct kind_capture *c = user;
    buf_append(is_raw ? &c->raw : &c->text, bytes, n);
    buf_append(&c->wire, bytes, n);
    char kind = is_raw ? 1 : 0;
    for (size_t i = 0; i < n; i++)
        buf_append(&c->kinds, &kind, 1);
}

/* Feed the whole input as one block and return the rendered text. */
static char *render_width(const char *input, int wrap_width)
{
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, wrap_width, 0);
    md_feed(m, input, strlen(input));
    md_flush(m);
    md_free(m);
    return buf_steal(&out);
}

static char *render_whole(const char *input)
{
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 0, 0);
    md_set_whole_input(m);
    md_feed(m, input, strlen(input));
    md_flush(m);
    md_free(m);
    return buf_steal(&out);
}

static char *render_one(const char *input)
{
    return render_width(input, 0);
}

static char *render_split(const char *input, int wrap_width, size_t split)
{
    struct buf out;
    buf_init(&out);
    size_t len = strlen(input);
    struct md_renderer *m = md_new(capture, &out, wrap_width, 0);
    md_feed(m, input, split);
    md_feed(m, input + split, len - split);
    md_flush(m);
    md_free(m);
    return buf_steal(&out);
}

static char *render_bytewise(const char *input, int wrap_width)
{
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, wrap_width, 0);
    for (size_t i = 0; input[i]; i++)
        md_feed(m, input + i, 1);
    md_flush(m);
    md_free(m);
    return buf_steal(&out);
}

/* ---------- pass-through ---------- */

static void test_plain_ascii(void)
{
    char *got = render_one("hello world");
    EXPECT_STR_EQ(got, "hello world");
    free(got);
}

static void test_utf8_passthrough(void)
{
    /* "héllo €" — multibyte chars must survive untouched. */
    const char *in = "h\xC3\xA9llo \xE2\x82\xAC";
    char *got = render_one(in);
    EXPECT_STR_EQ(got, in);
    free(got);
}

static void test_empty(void)
{
    char *got = render_one("");
    EXPECT_STR_EQ(got, "");
    free(got);
}

/* ---------- blank-line collapsing ---------- */

static void test_single_blank_line_preserved(void)
{
    /* One blank line between paragraphs is the canonical gap — kept. */
    char *got = render_one("a\n\nb");
    EXPECT_STR_EQ(got, "a\n\nb");
    free(got);
}

static void test_multiple_blank_lines_collapse(void)
{
    /* Several blank lines collapse to a single-line gap. */
    char *got = render_one("a\n\n\n\nb");
    EXPECT_STR_EQ(got, "a\n\nb");
    free(got);
}

static void test_leading_blank_lines_stripped(void)
{
    /* Blank lines before the first content have no gap to open. */
    char *got = render_one("\n\n\ntext");
    EXPECT_STR_EQ(got, "text");
    free(got);
}

static void test_blank_lines_preserved_in_code_fence(void)
{
    /* Fenced code is verbatim — its interior blank lines survive. */
    char *got = render_one("```\nfoo\n\n\nbar\n```\n");
    EXPECT_STR_EQ(got, DIM "foo\n\n\nbar\n" OFF);
    free(got);
}

static void test_collapse_blank_lines_split_across_feeds(void)
{
    /* The blank run straddles a feed boundary — the boundary flag carries across feeds so the gap
     * still collapses to one line. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 0, 0);
    md_feed(m, "a\n\n", 3);
    md_feed(m, "\n\nb", 3);
    md_flush(m);
    md_free(m);
    char *got = buf_steal(&out);
    EXPECT_STR_EQ(got, "a\n\nb");
    free(got);
}

/* ---------- bold ---------- */

static void test_bold_simple(void)
{
    char *got = render_one("**hi**");
    EXPECT_STR_EQ(got, BLD "hi" OFF);
    free(got);
}

static void test_bold_in_sentence(void)
{
    char *got = render_one("a **b** c");
    EXPECT_STR_EQ(got, "a " BLD "b" OFF " c");
    free(got);
}

/* ---------- italic ---------- */

static void test_italic_star(void)
{
    char *got = render_one("a *b* c");
    EXPECT_STR_EQ(got, "a " ITAL "b" ITAL_OFF " c");
    free(got);
}

static void test_italic_underscore(void)
{
    char *got = render_one("_b_");
    EXPECT_STR_EQ(got, ITAL "b" ITAL_OFF);
    free(got);
}

/* ---------- inline code ---------- */

static void test_inline_code(void)
{
    char *got = render_one("a `read` b");
    EXPECT_STR_EQ(got, "a " CODE "read" CODE_OFF " b");
    free(got);
}

/* ---------- the weird case: bold-around-code ---------- */

static void test_bold_around_code(void)
{
    /* **`read`** must produce bold-on, cyan-on, "read", cyan-off, bold-off. The verbatim-cyan
     * "read" comes through because inline-code spans don't process inner markers. */
    char *got = render_one("**`read`**");
    EXPECT_STR_EQ(got, BLD CODE "read" CODE_OFF OFF);
    free(got);
}

/* ---------- headings ---------- */

static void test_heading_h3(void)
{
    char *got = render_one("### What it does\n");
    EXPECT_STR_EQ(got, BLD "What it does" OFF "\n");
    free(got);
}

static void test_heading_end_closes_emphasis(void)
{
    char *got = render_one("# *a **b\nprose");
    EXPECT_STR_EQ(got, BLD ITAL "a " BLD "b" OFF BLD ITAL_OFF OFF "\n\nprose");
    free(got);
}

static void test_heading_then_paragraph(void)
{
    /* The renderer supplies the blank line between a heading and the content that follows, whether
     * or not the source has one. */
    char *got = render_one("## Tech\nDetails");
    EXPECT_STR_EQ(got, BLD "Tech" OFF "\n\nDetails");
    free(got);
}

static void test_hash_no_space_is_text(void)
{
    /* `#define` is not a heading — needs a space after the hashes. */
    char *got = render_one("#define X");
    EXPECT_STR_EQ(got, "#define X");
    free(got);
}

static void test_heading_h4_to_h6(void)
{
    /* Models use the deeper heading levels for subsections; all six CommonMark levels render, seven
     * or more hashes stay literal. */
    char *got = render_one("#### Missing tests (advisory)\n");
    EXPECT_STR_EQ(got, BLD "Missing tests (advisory)" OFF "\n");
    free(got);
    got = render_one("##### Level five\n");
    EXPECT_STR_EQ(got, BLD "Level five" OFF "\n");
    free(got);
    got = render_one("###### Level six\n");
    EXPECT_STR_EQ(got, BLD "Level six" OFF "\n");
    free(got);
    got = render_one("####### not a heading\n");
    EXPECT_STR_EQ(got, "####### not a heading\n");
    free(got);
}

static void test_split_heading_h4(void)
{
    /* `#### ` arrives across feeds. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 0, 0);
    md_feed(m, "###", 3);
    md_feed(m, "# title\n", 8);
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    EXPECT_STR_EQ(s, BLD "title" OFF "\n");
    free(s);
}

static void test_heading_blank_separation(void)
{
    /* A heading owes a blank line to whatever follows. Models emit that blank inconsistently, so
     * the renderer supplies it when missing… */
    char *got = render_one("#### Missing tests (advisory)\n- one\n");
    EXPECT_STR_EQ(got, BLD "Missing tests (advisory)" OFF "\n\n" BUL "one\n");
    free(got);

    /* …and does not double it when the source already has one. */
    got = render_one("#### Missing tests (advisory)\n\n- one\n");
    EXPECT_STR_EQ(got, BLD "Missing tests (advisory)" OFF "\n\n" BUL "one\n");
    free(got);

    /* A heading at EOF takes no trailing blank. */
    got = render_one("## End\n");
    EXPECT_STR_EQ(got, BLD "End" OFF "\n");
    free(got);

    /* Consecutive headings get the supplied blank between them. */
    got = render_one("## One\n## Two\n");
    EXPECT_STR_EQ(got, BLD "One" OFF "\n\n" BLD "Two" OFF "\n");
    free(got);

    /* The owed blank survives a feed boundary. */
    got = render_split("## Head\nbody", 0, 8);
    EXPECT_STR_EQ(got, BLD "Head" OFF "\n\nbody");
    free(got);
}

static void test_heading_blank_above(void)
{
    char *got = render_one("intro\n## Head\n");
    EXPECT_STR_EQ(got, "intro\n\n" BLD "Head" OFF "\n");
    free(got);

    got = render_one("intro\n\n## Head\n");
    EXPECT_STR_EQ(got, "intro\n\n" BLD "Head" OFF "\n");
    free(got);

    got = render_one("---\n## Head\n");
    EXPECT_STR_EQ(got, HRULE "\n\n" BLD "Head" OFF "\n");
    free(got);

    /* An empty last code line already shows as a blank line. */
    got = render_one("```\ncode\n\n```\n## Head\n");
    EXPECT_STR_EQ(got, DIM "code\n\n" OFF BLD "Head" OFF "\n");
    free(got);

    /* The line start defers at each hash and must supply the blank once. */
    got = render_bytewise("---\n## Head\n", 0);
    EXPECT_STR_EQ(got, HRULE "\n\n" BLD "Head" OFF "\n");
    free(got);
}

/* ---------- code fence ---------- */

static void test_code_fence(void)
{
    /* Marker lines are consumed entirely (including their \n) so the dim region wraps only the
     * content lines. */
    char *got = render_one("```\nfoo\nbar\n```\n");
    EXPECT_STR_EQ(got, DIM "foo\nbar\n" OFF);
    free(got);
}

static void test_code_fence_tab_expanded_to_four_spaces(void)
{
    /* Fence body bypasses the wrap engine; emit_text substitutes \t with 4 spaces before either
     * branch so terminals don't expand tabs to inconsistent column-multiple-of-8 stops. */
    char *got = render_one("```\n\thello\n```\n");
    EXPECT(strchr(got, '\t') == NULL);
    EXPECT(strstr(got, "    hello") != NULL);
    free(got);
}

static void test_code_fence_with_lang(void)
{
    /* Code fence with a language identifier — only the fenced content is rendered. */
    char *got = render_one("```c\nint x;\n```\n");
    EXPECT_STR_EQ(got, DIM "int x;\n" OFF);
    free(got);
}

static void test_code_fence_lang_with_attrs(void)
{
    /* Fence opener with extra info-string tokens — the entire opener line is consumed and only
     * fenced content is rendered. */
    char *got = render_one("```python title=\"x.py\"\nprint(1)\n```\n");
    EXPECT_STR_EQ(got, DIM "print(1)\n" OFF);
    free(got);
}

static void test_code_fence_lang_split_across_feeds(void)
{
    /* Fence opener spans feeds — the opener defers until we have \n, so the fence opens correctly
     * on the second feed. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 0, 0);
    md_feed(m, "```py", 5);
    md_feed(m, "thon\nint x;\n```\n", 16);
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    EXPECT_STR_EQ(s, DIM "int x;\n" OFF);
    free(s);
}

static void test_code_fence_inner_markers_verbatim(void)
{
    /* `*` inside a fence must NOT toggle italic; the fence is verbatim. */
    char *got = render_one("```\n*not italic*\n```\n");
    EXPECT_STR_EQ(got, DIM "*not italic*\n" OFF);
    free(got);
}

static void test_code_fence_inner_with_info_is_content(void)
{
    /* A ```python line inside a ``` fence has an info string, so it is content, not a closer. */
    const char *in = "```markdown\n# Title\n```python\ndef f(): pass\n```\n";
    char *got = render_one(in);
    const char *want = DIM "# Title\n```python\ndef f(): pass\n" OFF;
    EXPECT_STR_EQ(got, want);
    free(got);
}

static void test_code_fence_four_backticks_wraps_three(void)
{
    /* A 4-backtick fence stays open across inner ``` lines — common pattern for documenting code
     * that itself contains backticks. */
    const char *in = "````\nthis has ```inner``` text\n````\n";
    char *got = render_one(in);
    const char *want = DIM "this has ```inner``` text\n" OFF;
    EXPECT_STR_EQ(got, want);
    free(got);
}

static void test_code_fence_three_backticks_dont_close_four(void)
{
    /* A 3-backtick line inside a 4-backtick fence stays as content. */
    const char *in = "````\nbody\n```\nstill body\n````\n";
    char *got = render_one(in);
    const char *want = DIM "body\n```\nstill body\n" OFF;
    EXPECT_STR_EQ(got, want);
    free(got);
}

static void test_code_fence_closer_with_trailing_spaces(void)
{
    /* CommonMark allows trailing whitespace on the closer line. */
    char *got = render_one("```\nfoo\n```   \n");
    EXPECT_STR_EQ(got, DIM "foo\n" OFF);
    free(got);
}

static void test_code_fence_crlf_closer(void)
{
    /* CRLF line endings — the trailing \r before \n must be treated as whitespace, otherwise the
     * closer is misread as content. */
    char *got = render_one("```\r\nfoo\r\n```\r\n");
    EXPECT_STR_EQ(got, DIM "foo\r\n" OFF);
    free(got);
}

static void test_code_fence_crlf_lang(void)
{
    /* CRLF on the opener line — \r before \n is treated as whitespace and does not leak into
     * rendered output. */
    char *got = render_one("```python\r\nx = 1\r\n```\r\n");
    EXPECT_STR_EQ(got, DIM "x = 1\r\n" OFF);
    free(got);
}

/* ---------- list markers ---------- */

static void test_star_space_is_list_marker(void)
{
    /* `* foo` at line start renders as a dim bullet — must not enter italic. */
    char *got = render_one("* foo");
    EXPECT_STR_EQ(got, BUL "foo");
    free(got);
}

static void test_dash_list_passthrough(void)
{
    /* `- foo` renders as a dim bullet. */
    char *got = render_one("- foo");
    EXPECT_STR_EQ(got, BUL "foo");
    free(got);
}

static void test_numbered_list_passthrough(void)
{
    char *got = render_one("1. foo\n2. bar");
    EXPECT_STR_EQ(got, DIM "1. " OFF "foo\n" DIM "2. " OFF "bar");
    free(got);
}

static void test_list_with_bold(void)
{
    /* Snippet pattern: `- **bold**: rest` */
    char *got = render_one("- **bold**: rest");
    EXPECT_STR_EQ(got, BUL BLD "bold" OFF ": rest");
    free(got);
}

static void test_bullet_collapses_padded_marker(void)
{
    /* Some models pad the marker for alignment (`-   foo`); the extra spaces collapse to the
     * bullet's own single space. */
    char *got = render_one("-   foo");
    EXPECT_STR_EQ(got, BUL "foo");
    free(got);
}

static void test_numbered_collapses_padded_marker(void)
{
    /* Ordered marker padded for alignment (`1.  foo`) collapses to a single separating space, so
     * the first line aligns with the hanging indent used for wrapped continuation rows. */
    char *got = render_one("1.  foo\n10. bar");
    EXPECT_STR_EQ(got, DIM "1. " OFF "foo\n" DIM "10. " OFF "bar");
    free(got);
}

static void test_padded_marker_indent_preserved(void)
{
    /* Leading indent survives the collapse of the trailing padding. */
    char *got = render_one("  -   foo");
    EXPECT_STR_EQ(got, "  " BUL "foo");
    free(got);
}

static void test_padded_marker_split_across_feeds(void)
{
    /* The padding run straddles a feed boundary: the marker is emitted at once, and the padding
     * continuing into the next feed is dropped rather than rendered as content. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 0, 0);
    md_feed(m, "1.  ", 4); /* delimiter + spaces, run reaches buffer end */
    md_feed(m, "  foo", 5);
    md_flush(m);
    md_free(m);
    char *got = buf_steal(&out);
    EXPECT_STR_EQ(got, DIM "1. " OFF "foo");
    free(got);
}

/* An ordered marker with no item text renders eagerly at EOF: there's no thematic-break
 * ambiguity for digits, so the marker isn't deferred and the padding (if any) still collapses to
 * one space. */
static void test_numbered_marker_only_at_eof(void)
{
    char *got = render_one("1. ");
    EXPECT_STR_EQ(got, DIM "1. " OFF);
    free(got);
    got = render_one("1.   ");
    EXPECT_STR_EQ(got, DIM "1. " OFF);
    free(got);
    got = render_one("2) ");
    EXPECT_STR_EQ(got, DIM "2) " OFF);
    free(got);
}

static void test_bullet_marker_only_at_eof_stays_literal(void)
{
    /* At EOF a lone marker and space could still have become a thematic break, so it stays
     * literal. */
    char *got = render_one("- ");
    EXPECT_STR_EQ(got, "- ");
    free(got);
    got = render_one("*   ");
    EXPECT_STR_EQ(got, "*   ");
    free(got);
}

static void test_bare_marker_no_space_stays_literal(void)
{
    /* A marker char with no following space is not a list marker — it stays literal at EOF,
     * matching the streaming path. */
    char *got = render_one("-");
    EXPECT_STR_EQ(got, "-");
    free(got);
    got = render_one("1.");
    EXPECT_STR_EQ(got, "1.");
    free(got);
}

/* ---------- em dash spacing ---------- */

static void test_em_dash_tight_gets_spaced(void)
{
    char *got = render_one("Yes" EMD "this works");
    EXPECT_STR_EQ(got, "Yes " EMD " this works");
    free(got);
}

static void test_em_dash_spaced_stays_spaced(void)
{
    char *got = render_one("Yes " EMD " this works");
    EXPECT_STR_EQ(got, "Yes " EMD " this works");
    free(got);
}

static void test_em_dash_spaces_only_the_crowded_side(void)
{
    char *got = render_one("Yes" EMD " this");
    EXPECT_STR_EQ(got, "Yes " EMD " this");
    free(got);
    got = render_one("Yes " EMD "this");
    EXPECT_STR_EQ(got, "Yes " EMD " this");
    free(got);
}

static void test_em_dash_neighbors_are_rendered_glyphs(void)
{
    /* Emphasis delimiters render as style changes, not glyphs, so they must not stand in for the
     * dash's neighbors: the space belongs on the side the reader sees. */
    char *got = render_one("**word" EMD "** next");
    EXPECT_STR_EQ(got, BLD "word " EMD OFF " next");
    free(got);
    /* The trailing space resolves against the next rendered glyph, so it lands after the style
     * opener — no inline role sets underline, reverse, or a background, so a styled space and a
     * plain one are the same cells. */
    got = render_one("word" EMD "**bold**");
    EXPECT_STR_EQ(got, "word " EMD BLD " bold" OFF);
    free(got);
    got = render_one("`code`" EMD "word");
    EXPECT_STR_EQ(got, CODE "code" CODE_OFF " " EMD " word");
    free(got);
    got = render_one("word" EMD "` code`");
    EXPECT_STR_EQ(got, "word " EMD CODE " code" CODE_OFF);
    free(got);
}

static void test_em_dash_next_to_literal_marker(void)
{
    /* A whitespace-flanked marker opens nothing and renders as itself, so the dash crowds it. */
    char *got = render_one("word" EMD "* text");
    EXPECT_STR_EQ(got, "word " EMD " * text");
    free(got);
}

static void test_em_dash_before_emphasis_closer(void)
{
    /* The closing marker renders as a style change, so the space after it is the only one. */
    char *got = render_one("*aside" EMD "* rest");
    EXPECT_STR_EQ(got, ITAL "aside " EMD ITAL_OFF " rest");
    free(got);
}

static void test_em_dash_spacing_is_symmetric_around_digits(void)
{
    /* Every glyph crowds equally: a digit on one side must not leave the dash welded to the word
     * on the other. */
    char *got = render_one("GPT-5" EMD "this model");
    EXPECT_STR_EQ(got, "GPT-5 " EMD " this model");
    free(got);
    got = render_one("ISO" EMD "9001");
    EXPECT_STR_EQ(got, "ISO " EMD " 9001");
    free(got);
    got = render_one("**2014**" EMD "2015");
    EXPECT_STR_EQ(got, BLD "2014" OFF " " EMD " 2015");
    free(got);
}

static void test_em_dash_at_stream_edges(void)
{
    /* Nothing precedes the first byte of a response, so there is no glyph to separate from. */
    char *got = render_one(EMD "aside");
    EXPECT_STR_EQ(got, EMD " aside");
    free(got);
}

static void test_em_dash_before_line_break_uses_soft_join(void)
{
    /* The joined line supplies the right-hand space. */
    char *got = render_one("clause" EMD "\nnext");
    EXPECT_STR_EQ(got, "clause " EMD " next");
    free(got);
}

static void test_em_dash_in_code_stays_tight(void)
{
    /* Code is quoted source: spacing it would misrepresent what it says. */
    char *got = render_one("`a" EMD "b`");
    EXPECT_STR_EQ(got, CODE "a" EMD "b" CODE_OFF);
    free(got);
    got = render_one("```\na" EMD "b\n```\n");
    EXPECT_STR_EQ(got, DIM "a" EMD "b\n" OFF);
    free(got);
}

static void test_non_em_dash_glyph_stays_eager(void)
{
    /* Only an em dash needs its right neighbor; other glyphs sharing its lead byte must not wait
     * for the next feed. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 0, 0);
    md_feed(m, "a\xe2\x80\xa6", 4); /* … */
    EXPECT_MEM_EQ(out.data, out.len, "a\xe2\x80\xa6", 4);
    md_flush(m);
    md_free(m);
    buf_free(&out);
}

static void test_em_dash_split_across_feeds(void)
{
    /* The dash and its right neighbor can arrive in separate feeds; both must be seen before
     * either side can be spaced. */
    char *got = render_split("Yes" EMD "this", 0, 4);
    EXPECT_STR_EQ(got, "Yes " EMD " this");
    free(got);
    got = render_bytewise("Yes" EMD "this", 0);
    EXPECT_STR_EQ(got, "Yes " EMD " this");
    free(got);
}

/* ---------- streaming: marker split across feeds ---------- */

static void test_split_double_star(void)
{
    /* `**` arrives as `*` then `*` — must produce a single bold toggle. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 0, 0);
    md_feed(m, "*", 1);
    md_feed(m, "*hi*", 4);
    md_feed(m, "*", 1);
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    EXPECT_STR_EQ(s, BLD "hi" OFF);
    free(s);
}

static void test_split_inline_code(void)
{
    /* `` ` `` arrives at end of one feed; check it doesn't fence-mistake. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 0, 0);
    md_feed(m, "x ", 2); /* clear at_line_start */
    md_feed(m, "`", 1);
    md_feed(m, "y`", 2);
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    EXPECT_STR_EQ(s, "x " CODE "y" CODE_OFF);
    free(s);
}

static void test_split_fence_at_line_start(void)
{
    /* Fence open arrives across three feeds, all at line start. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 0, 0);
    md_feed(m, "`", 1);
    md_feed(m, "`", 1);
    md_feed(m, "`\nbody\n```\n", 11);
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    EXPECT_STR_EQ(s, DIM "body\n" OFF);
    free(s);
}

static void test_split_heading(void)
{
    /* `### ` arrives across feeds. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 0, 0);
    md_feed(m, "##", 2);
    md_feed(m, "# title\n", 8);
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    EXPECT_STR_EQ(s, BLD "title" OFF "\n");
    free(s);
}

/* ---------- feed partition invariance ---------- */

static void test_feed_partition_invariance(void)
{
    /* Provider deltas can split at any byte, so parsing and wrap wire output must not depend on
     * where feed boundaries happen to land. */
    static const struct {
        const char *input;
        int wrap_width;
    } cases[] = {
        {"plain **bold** and _italic_ with `code`", 0},
        {"first line\nsecond line\n\n  - **item**\n\n## Heading\n", 0},
        {"#### Section\n- one\n- two\n", 0},
        {"## Head\n\nbody text\n", 0},
        {"````markdown\n```c\nx = 1;\n```\n````\n", 0},
        {"| Name | Note |\n|---|---|\n| one | **two** |\n", 40},
        {"- alpha **bravo charlie** delta echo foxtrot", 16},
        {"\\*a\\* \\_b\\_ \\\\ one\\\ntwo __init__ *x_y* _p *q* r_", 0},
        {"| a | b |\n|---|---|\n| x \\| y | z |\n", 40},
    };

    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        size_t len = strlen(cases[c].input);
        char *whole = render_width(cases[c].input, cases[c].wrap_width);
        for (size_t split = 0; split <= len; split++) {
            char *partitioned = render_split(cases[c].input, cases[c].wrap_width, split);
            EXPECT_STR_EQ(partitioned, whole);
            free(partitioned);
        }
        char *bytewise = render_bytewise(cases[c].input, cases[c].wrap_width);
        EXPECT_STR_EQ(bytewise, whole);
        free(bytewise);
        free(whole);
    }
}

static void test_feed_emits_prose_eagerly(void)
{
    /* Public feeds must emit prose without waiting for another delta or flush. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 100, 0);

    md_feed(m, "alpha ", 6);
    EXPECT_MEM_EQ(out.data, out.len, "alpha ", 6);
    md_feed(m, "beta", 4);
    EXPECT_MEM_EQ(out.data, out.len, "alpha beta", 10);
    md_flush(m);
    EXPECT_MEM_EQ(out.data, out.len, "alpha beta", 10);

    md_free(m);
    buf_free(&out);
}

static void test_feed_emits_definite_block_break_eagerly(void)
{
    /* A provisional bullet proves the prose boundary while its own line remains held. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 100, 0);

    md_feed(m, "alpha\n* ", 8);
    EXPECT_MEM_EQ(out.data, out.len, "alpha\n", 6);

    md_free(m);
    buf_free(&out);
}

static void test_short_fence_candidate_reaches_inline_dispatch(void)
{
    /* Conservative block lookahead must not hide a short run from line-start dispatch. */
    char *got = render_one("`\n");
    EXPECT_STR_EQ(got, CODE CODE_OFF "\n");
    free(got);
}

static void test_indented_fence_prefix_normalizes_before_defer(void)
{
    /* Eligible fence indentation is discarded before an incomplete opener waits for more. */
    char *got = render_one("   ````");
    EXPECT_STR_EQ(got, "````");
    free(got);
}

/* ---------- flush behavior ---------- */

static void test_flush_emits_unterminated_marker(void)
{
    /* A `**bold` with no closing — flush should emit the bold-on but close it cleanly so the
     * terminal isn't left in a styled state. */
    char *got = render_one("**bold");
    EXPECT_STR_EQ(got, BLD "bold" OFF);
    free(got);
}

static void test_flush_emits_pending_tail(void)
{
    /* A trailing `*` that never gets a partner — emit literally on flush. */
    char *got = render_one("foo*");
    EXPECT_STR_EQ(got, "foo*");
    free(got);
}

static void test_flush_closes_italic_at_eof(void)
{
    /* `*hi*` ends without a trailing byte; the closing `*` defers because the streaming loop can't
     * tell if a `**` would follow. md_flush must recognize that we're in_italic and treat the tail
     * `*` as the closer. */
    char *got = render_one("*hi*");
    EXPECT_STR_EQ(got, ITAL "hi" ITAL_OFF);
    free(got);
}

static void test_flush_closes_underscore_italic_at_eof(void)
{
    char *got = render_one("_hi_");
    EXPECT_STR_EQ(got, ITAL "hi" ITAL_OFF);
    free(got);
}

static void test_flush_closes_bold_at_eof(void)
{
    /* `**hi**` with no trailing byte after the second `**` — the closer defers and md_flush must
     * recognize the bold close. */
    char *got = render_one("**hi**");
    EXPECT_STR_EQ(got, BLD "hi" OFF);
    free(got);
}

static void test_flush_closes_fence_at_eof(void)
{
    /* Fenced block with no trailing newline after the closing ``` — the backticks defer (couldn't
     * see whether more would follow) and md_flush must recognize them as a valid closer. */
    char *got = render_one("```\nfoo\n```");
    EXPECT_STR_EQ(got, DIM "foo\n" OFF);
    free(got);
}

/* ---------- reset ---------- */

static void test_reset_clears_state(void)
{
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 0, 0);
    md_feed(m, "**still bold", 12);
    md_reset(m, 0, 0);
    buf_reset(&out);
    md_feed(m, "plain", 5);
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    /* No bold leakage from the previous turn. */
    EXPECT_STR_EQ(s, "plain");
    free(s);
}

/* ---------- emit callback contract ---------- */

static void test_emit_kind_separates_content_and_sgr(void)
{
    /* Labeling SGR as content would corrupt downstream visible-byte and newline state. */
    struct kind_capture c = {0};
    buf_init(&c.text);
    buf_init(&c.raw);
    struct md_renderer *m = md_new(capture_kind, &c, 0, 0);
    md_feed(m, "**b** `c`", 9);
    md_flush(m);
    md_free(m);
    EXPECT(capture_kinds_valid(&c));
    EXPECT_STR_EQ(c.text.data, "b c");
    EXPECT_STR_EQ(c.raw.data, BLD OFF CODE CODE_OFF);
    buf_free(&c.text);
    buf_free(&c.raw);
    buf_free(&c.wire);
    buf_free(&c.kinds);
}

static void test_emit_kind_marks_wrap_cursor_control_raw(void)
{
    /* Retro-wrap CSI moves are zero-width terminal control, not rendered text, and must bypass the
     * same downstream bookkeeping as SGR. */
    struct kind_capture c = {0};
    buf_init(&c.text);
    buf_init(&c.raw);
    struct md_renderer *m = md_new(capture_kind, &c, 10, 0);
    md_feed(m, "abc def ghi", 11);
    md_flush(m);
    md_free(m);
    EXPECT(capture_kinds_valid(&c));
    EXPECT_STR_EQ(c.text.data, "abc def gh\nghi");
    EXPECT_STR_EQ(c.raw.data, CUB(3) ERASE);
    buf_free(&c.text);
    buf_free(&c.raw);
    buf_free(&c.wire);
    buf_free(&c.kinds);
}

static void test_emit_kind_covers_table_paths(void)
{
    /* Aligned tables emit SGR directly and replay styled-cell metadata; narrow tables replay the
     * same cells through the wrap layer. */
    static const struct {
        const char *input;
        int wrap_width;
    } cases[] = {
        {"| H | V |\n|---|---|\n| x | **b** |\n", 40},
        {"| Key | Value |\n|---|---|\n| x | **alpha beta** |\n", 10},
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct kind_capture c = {0};
        buf_init(&c.text);
        buf_init(&c.raw);
        struct md_renderer *m = md_new(capture_kind, &c, cases[i].wrap_width, 0);
        md_feed(m, cases[i].input, strlen(cases[i].input));
        md_flush(m);
        md_free(m);
        EXPECT(capture_kinds_valid(&c));
        EXPECT(c.text.len > 0);
        EXPECT(c.raw.len > 0);
        EXPECT(strstr(c.raw.data, BLD) != NULL);
        buf_free(&c.text);
        buf_free(&c.raw);
        buf_free(&c.wire);
        buf_free(&c.kinds);
    }
}

/* ---------- public modes and state ---------- */

static void test_styled_mode_transition_soft_resets(void)
{
    /* The caller emits its own newline at a style seam, so md must reset to matching line-start and
     * wrap state. The heading checks parser state; the edge-space before the second seam leaves a
     * pending wrap to clear. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 5, 0);
    md_set_styled(m, 0);
    md_feed(m, "**quiet**", 9);
    md_set_styled(m, 1);
    buf_append(&out, "\n", 1); /* caller-owned seam */
    md_feed(m, "## H\n", 5);

    md_set_styled(m, 0);
    md_feed(m, "abcde ", 6);
    md_set_styled(m, 1);
    buf_append(&out, "\n", 1); /* caller-owned seam */
    md_feed(m, "x", 1);
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    EXPECT_STR_EQ(s, "quiet\n" BLD "H" OFF "\nabcde\nx");
    free(s);
}

static void test_in_table_tracks_buffering(void)
{
    /* The caller shows a composing spinner while tables silently buffer, so md_in_table must cover
     * exactly the interval in which no rows are emitted. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 40, 0);
    EXPECT(md_in_table(m) == 0);
    md_feed(m, "| A |\n|---|\n", 12);
    EXPECT(md_in_table(m) == 1);
    EXPECT(out.len == 0);
    md_feed(m, "| x |\n", 6);
    EXPECT(md_in_table(m) == 1);
    EXPECT(out.len == 0);
    md_feed(m, "after\n", 6);
    EXPECT(md_in_table(m) == 0);
    EXPECT(out.len > 0);
    md_flush(m);

    buf_reset(&out);
    md_reset(m, 40, 0);
    md_feed(m, "| A |\n|---|\n", 12);
    EXPECT(md_in_table(m) == 1);
    md_flush(m);
    EXPECT(md_in_table(m) == 0);
    EXPECT(out.len > 0);
    md_free(m);
    buf_free(&out);
}

/* ---------- markers inside code spans/fences must stay verbatim ---------- */

static void test_inline_code_bold_marker_verbatim(void)
{
    /* `**foo**` — bold-marker bytes inside backticks must not toggle bold. */
    char *got = render_one("see `**foo**` here");
    EXPECT_STR_EQ(got, "see " CODE "**foo**" CODE_OFF " here");
    free(got);
}

static void test_inline_code_underscore_verbatim(void)
{
    char *got = render_one("`compile_commands.json`");
    EXPECT_STR_EQ(got, CODE "compile_commands.json" CODE_OFF);
    free(got);
}

static void test_code_fence_all_markers_verbatim(void)
{
    char *got = render_one("```\n**bold** and _italic_ and `code`\n```\n");
    EXPECT_STR_EQ(got, DIM "**bold** and _italic_ and `code`\n" OFF);
    free(got);
}

/* ---------- intraword markers must stay literal ---------- */

static void test_intraword_underscore_literal(void)
{
    char *got = render_one("compile_commands.json symlink");
    EXPECT_STR_EQ(got, "compile_commands.json symlink");
    free(got);
}

static void test_intraword_star_literal(void)
{
    /* `5*3*7` — `*` between digits must not toggle italic. */
    char *got = render_one("5*3*7");
    EXPECT_STR_EQ(got, "5*3*7");
    free(got);
}

static void test_intraword_double_star_literal(void)
{
    /* `compile**name**rest` — `**` with alpha on the left can't open. */
    char *got = render_one("compile**name**rest");
    EXPECT_STR_EQ(got, "compile**name**rest");
    free(got);
}

static void test_underscore_at_word_boundary_opens(void)
{
    /* `_word_` — left side is start-of-stream, right side is alpha; the opening rule (left
     * non-alpha) is satisfied. Closing happens unconditionally because we're already in italic. */
    char *got = render_one("_word_");
    EXPECT_STR_EQ(got, ITAL "word" ITAL_OFF);
    free(got);
}

static void test_intraword_underscore_split_across_feeds(void)
{
    /* prev_byte from the previous feed must be remembered so that the `_` starting the next feed is
     * correctly seen as intraword. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 0, 0);
    md_feed(m, "compile", 7);
    md_feed(m, "_commands", 9);
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    EXPECT_STR_EQ(s, "compile_commands");
    free(s);
}

static void test_underscore_after_space_split_across_feeds(void)
{
    /* prev_byte = ' ' carried across feeds — `_` at start of next feed should open italic. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 0, 0);
    md_feed(m, "say ", 4);
    md_feed(m, "_yes_", 5);
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    EXPECT_STR_EQ(s, "say " ITAL "yes" ITAL_OFF);
    free(s);
}

/* ---------- emphasis must not open when right side is whitespace ---------- */

static void test_spaced_star_arithmetic(void)
{
    /* `5 * 3 * 7` — `*` flanked by spaces can't open italic. */
    char *got = render_one("5 * 3 * 7");
    EXPECT_STR_EQ(got, "5 * 3 * 7");
    free(got);
}

static void test_spaced_double_star(void)
{
    /* `5 ** 3` — `**` flanked by spaces can't open bold. */
    char *got = render_one("5 ** 3");
    EXPECT_STR_EQ(got, "5 ** 3");
    free(got);
}

static void test_indented_list_marker_literal(void)
{
    /* Indented `  * item` — line-start path catches this (up to 3 leading spaces are allowed before
     * a list marker), and renders it as a dim bullet with the indent preserved. */
    char *got = render_one("  * item");
    EXPECT_STR_EQ(got, "  " BUL "item");
    free(got);
}

static void test_underscore_with_space_right(void)
{
    /* `_ word` — `_` followed by space can't open italic. */
    char *got = render_one("a _ b");
    EXPECT_STR_EQ(got, "a _ b");
    free(got);
}

/* ---------- backslash escapes ---------- */

static void test_backslash_escapes_punctuation(void)
{
    char *got = render_one("\\*ptr \\_a\\_ \\[a\\] \\`x\\` \\\\ and \\q");
    EXPECT_STR_EQ(got, "*ptr _a_ [a] `x` \\ and \\q");
    free(got);
}

static void test_backslash_escapes_line_start_markers(void)
{
    char *got = render_one("\\# not a heading\n\n\\- not a bullet\n\n1\\. not a list");
    EXPECT_STR_EQ(got, "# not a heading\n\n- not a bullet\n\n1. not a list");
    free(got);
}

static void test_backslash_before_newline_is_hard_break(void)
{
    char *got = render_one("one\\\ntwo");
    EXPECT_STR_EQ(got, "one\ntwo");
    free(got);
}

static void test_backslash_after_url_is_hard_break(void)
{
    char *got = render_one("see https://example.com\\\nnext");
    EXPECT_STR_EQ(got, "see " URL("https://example.com") "\nnext");
    free(got);
}

static void test_backslash_escape_split_across_feeds(void)
{
    char *got = render_split("a \\*b*", 0, 3);
    EXPECT_STR_EQ(got, "a *b*");
    free(got);
}

static void test_backslash_is_literal_in_code(void)
{
    char *got = render_one("`a\\*b` and\n```\nc\\*d\n```\n");
    EXPECT_STR_EQ(got, CODE "a\\*b" CODE_OFF " and\n" DIM "c\\*d\n" OFF);
    free(got);
}

static void test_escaped_pipe_renders_in_table_cell(void)
{
    char *got = render_one("| a | b |\n|---|---|\n| x \\| y | `p \\| q` |\n");
    EXPECT(strstr(got, "x | y" TSEP CODE "p | q" CODE_OFF) != NULL);
    free(got);
}

/* ---------- emphasis delimiters ---------- */

static void test_underscore_does_not_close_star_italic(void)
{
    char *got = render_one("*set capture_output here* and _a *b* c_");
    EXPECT_STR_EQ(got, ITAL "set capture_output here" ITAL_OFF " and " ITAL "a *b* c" ITAL_OFF);
    free(got);
}

static void test_underscore_span_keeps_inner_identifiers(void)
{
    char *got = render_one("_see snake_case_name here_");
    EXPECT_STR_EQ(got, ITAL "see snake_case_name here" ITAL_OFF);
    free(got);
}

static void test_double_underscore_is_bold(void)
{
    char *got = render_one("__init__ and foo__bar__");
    EXPECT_STR_EQ(got, BLD "init" OFF " and foo__bar__");
    free(got);
}

static void test_bold_closes_only_with_its_delimiter(void)
{
    char *got = render_one("**a__b** __c**d__");
    EXPECT_STR_EQ(got, BLD "a__b" OFF " " BLD "c**d" OFF);
    free(got);
}

/* ---------- whole input ---------- */

static void test_whole_input_leaves_unclosed_openers_literal(void)
{
    char *got = render_whole("run(args, *, stdin, ** kwargs) with void *p and _x");
    EXPECT_STR_EQ(got, "run(args, *, stdin, ** kwargs) with void *p and _x");
    free(got);
}

static void test_whole_input_opens_spans_closed_in_the_paragraph(void)
{
    char *got = render_whole("*a* **b\nc** *d `e*` f* __g__\n\n*h\n\ni*");
    EXPECT_STR_EQ(got, ITAL "a" ITAL_OFF " " BLD "b c" OFF " " ITAL "d " CODE "e*" CODE_OFF
                            " f" ITAL_OFF " " BLD "g" OFF "\n\n*h\n\ni*");
    free(got);
}

static void test_whole_input_closer_must_precede_the_next_block(void)
{
    char *got = render_whole("*args\n# Heading*\n\n*a\n- b*\n\n*c `d\ne*\n\n*f `g\n# h*");
    EXPECT_STR_EQ(got, "*args\n\n" BLD "Heading*" OFF "\n\n*a\n" BUL "b*\n\n" ITAL "c " CODE
                       "d" CODE_OFF " e" ITAL_OFF "\n\n*f " CODE "g" CODE_OFF "\n\n" BLD "h*" OFF);
    free(got);
}

static void test_whole_input_closes_only_after_text(void)
{
    char *got = render_whole("*a * b* and *c**** d and # *e\n\n# *f\ng *h*");
    EXPECT_STR_EQ(got, ITAL "a * b" ITAL_OFF " and *c**** d and # *e\n\n" BLD "*f" OFF "\n\ng " ITAL
                            "h" ITAL_OFF);
    free(got);
}

static void test_whole_input_pairs_runs_as_emphasis_reads_them(void)
{
    char *got = render_whole("*a **b** c* and **d* e");
    EXPECT_STR_EQ(got, ITAL "a " BLD "b" OFF " c" ITAL_OFF " and **d* e");
    free(got);
}

static void test_table_cells_open_only_closed_spans(void)
{
    char *got = render_one("| a | b |\n|---|---|\n| *args | **x** |\n");
    EXPECT(strstr(got, "*args" TSEP BLD "x" OFF) != NULL);
    free(got);
}

/* ---------- long fence opener split across deltas ---------- */

static void test_fence_long_info_split_across_feeds(void)
{
    /* An opener split mid-info stays buffered until its newline, so the closer cannot open a new
     * fence. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 0, 0);
    md_feed(m, "```python title=\"some/very/long/", 32);
    md_feed(m, "path/here.py\"\nx = 1\n```\n", 25);
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    EXPECT_STR_EQ(s, DIM "x = 1\n" OFF);
    free(s);
}

/* ---------- soft-break joining ---------- */

static void test_soft_join_after_closing_bold(void)
{
    /* A list item ending in `.**` soft-joins its indented continuation with exactly one space. */
    char *got =
        render_one("- **P3 `src/path:line` - lorem ipsum.**\n  The detailed explanation follows.");
    EXPECT_STR_EQ(got, BUL BLD "P3 " CODE "src/path:line" CODE_OFF " - lorem ipsum." OFF
                               " The detailed explanation follows.");
    free(got);
}

static void test_eof_thematic_no_trailing_newline(void)
{
    /* At EOF the marker line is complete without its newline, so it renders as a divider. */
    char *got = render_one("section\n---");
    EXPECT_STR_EQ(got, "section\n" HRULE "\n");
    free(got);
}

static void test_eof_setext_h1_no_trailing_newline(void)
{
    /* Same for setext h1 underline `=====`. */
    char *got = render_one("Heading\n=====");
    EXPECT_STR_EQ(got, "Heading\n=====");
    free(got);
}

static void test_eof_setext_h2_no_trailing_newline(void)
{
    /* `-----` is both a setext h2 underline and a thematic break; we don't render setext, so it
     * becomes the dim divider — matching the streaming path for `Heading\n-----\n`. */
    char *got = render_one("Heading\n-----");
    EXPECT_STR_EQ(got, "Heading\n" HRULE "\n");
    free(got);
}

static void test_eof_thematic_spaced_no_trailing_newline(void)
{
    char *got = render_one("section\n_ _ _");
    EXPECT_STR_EQ(got, "section\n" HRULE "\n");
    free(got);
}

static void test_eof_bare_thematic_no_trailing_newline(void)
{
    /* Input that is *only* a thematic break (no preceding line) and ends without a newline still
     * renders as the divider, not literal dashes. */
    char *got = render_one("---");
    EXPECT_STR_EQ(got, HRULE "\n");
    free(got);
}

static void test_crlf_thematic_break(void)
{
    /* CRLF line endings — \r before \n in the marker line must be treated as whitespace by the
     * soft-break thematic scan, so the marker is recognized and rendered as a divider. */
    char *got = render_one("section\n---\r\nnext");
    EXPECT_STR_EQ(got, "section\n" HRULE "\nnext");
    free(got);
}

static void test_eof_soft_join_digits(void)
{
    /* At EOF `2024` can no longer become a list marker, so the lines soft-join. */
    char *got = render_one("foo\n2024");
    EXPECT_STR_EQ(got, "foo 2024");
    free(got);
}

static void test_eof_soft_join_dash_alone(void)
{
    /* "foo\n-" at EOF — could have been `- item` but didn't. */
    char *got = render_one("foo\n-");
    EXPECT_STR_EQ(got, "foo -");
    free(got);
}

static void test_eof_soft_join_hash_alone(void)
{
    /* "foo\n#" at EOF — could have been heading but no space follows. */
    char *got = render_one("foo\n#");
    EXPECT_STR_EQ(got, "foo #");
    free(got);
}

static void test_eof_hard_break_trailing_spaces_ambiguous_prefix(void)
{
    /* With two trailing spaces, the same EOF ambiguity resolves as a hard break. */
    char *got = render_one("foo  \n#");
    EXPECT_STR_EQ(got, "foo  \n#");
    free(got);
    got = render_one("foo  \n-");
    EXPECT_STR_EQ(got, "foo  \n-");
    free(got);
    got = render_one("foo  \n2024");
    EXPECT_STR_EQ(got, "foo  \n2024");
    free(got);
}

static void test_hard_break_crlf(void)
{
    /* CRLF line ending: the \r is part of the terminator, so it must not reset the trailing-space
     * run before the \n is classified — "foo  \r\nbar" is a hard break, like its \n-only
     * counterpart. */
    char *got = render_one("foo  \r\nbar");
    EXPECT_STR_EQ(got, "foo  \r\nbar");
    free(got);
}

static void test_eof_hard_break_blank(void)
{
    /* "foo\n   " at EOF (just whitespace after \n) — emit \n (paragraph terminator); the trailing
     * whitespace is dropped. */
    char *got = render_one("foo\n   ");
    EXPECT_STR_EQ(got, "foo\n");
    free(got);
}

static void test_soft_break_simple_join(void)
{
    /* Single \n inside a paragraph is treated as a space (CommonMark). */
    char *got = render_one("foo\nbar");
    EXPECT_STR_EQ(got, "foo bar");
    free(got);
}

static void test_soft_break_skip_leading_whitespace(void)
{
    /* Leading whitespace on the joined line is absorbed so we don't double-space. */
    char *got = render_one("foo\n   bar");
    EXPECT_STR_EQ(got, "foo bar");
    free(got);
}

static void test_soft_break_no_double_space(void)
{
    /* Trailing space on the source line + \n must not produce two spaces in the joined output. */
    char *got = render_one("foo \nbar");
    EXPECT_STR_EQ(got, "foo bar");
    free(got);
}

static void test_hard_break_trailing_two_spaces(void)
{
    /* Two trailing spaces force a hard break; the spaces stay at the end of the line, where they
     * are invisible. */
    char *got = render_one("foo  \nbar");
    EXPECT_STR_EQ(got, "foo  \nbar");
    free(got);
}

static void test_hard_break_trailing_two_spaces_after_code_span(void)
{
    /* A code span closed at a hard break, then an indented continuation: the break holds, with no
     * double space. */
    char *got = render_one("`x`  \n  bar");
    EXPECT_STR_EQ(got, CODE "x" CODE_OFF "  \n  bar");
    free(got);
}

static void test_hard_break_trailing_spaces_split_across_feeds(void)
{
    /* The trailing spaces and the \n arrive in separate feeds. The hard-break count is renderer
     * state (m->trailing_spaces), so it still fires — a buffer-only scan would miss it. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 0, 0);
    md_feed(m, "foo  ", 5); /* content + 2 trailing spaces */
    md_feed(m, "\nbar", 4); /* newline + next line, separate feed */
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    EXPECT_STR_EQ(s, "foo  \nbar");
    free(s);
}

static void test_hard_break_separates_unstyled_bold_phrases(void)
{
    /* The shape the Responses providers stream for reasoning summaries: bold phrases joined by
     * injected hard breaks, rendered unstyled. With the bold markers consumed invisibly, the
     * break is the only boundary keeping the phrases off one run-on line. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 80, 0);
    md_set_styled(m, 0);
    md_feed(m, "**First phrase**", strlen("**First phrase**"));
    md_feed(m, "  \n", strlen("  \n"));
    md_feed(m, "**Second phrase**", strlen("**Second phrase**"));
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    EXPECT_STR_EQ(s, "First phrase  \nSecond phrase");
    free(s);
}

static void test_soft_break_single_trailing_space(void)
{
    /* A single trailing space is below the hard-break threshold, so the line still soft-joins — and
     * to exactly one space, not two. */
    char *got = render_one("foo \nbar");
    EXPECT_STR_EQ(got, "foo bar");
    free(got);
}

static void test_hard_break_carries_emphasis(void)
{
    /* A hard break is inline, so bold continues across it and the trailing `**` closes it. */
    char *got = render_one("**foo  \nbar**");
    EXPECT_STR_EQ(got, BLD "foo  \nbar" OFF);
    free(got);
}

static void test_trailing_spaces_before_delimiter_soft_join(void)
{
    /* The two spaces sit before the closing `**`, not before the \n, so the line ends with a
     * delimiter — a soft join, not a hard break. The consumed delimiter clears the trailing-space
     * run. */
    char *got = render_one("**foo  **\nbar");
    EXPECT_STR_EQ(got, BLD "foo  " OFF " bar");
    free(got);
}

static void test_hard_break_before_block_closes_emphasis(void)
{
    /* A following block wins over the hard break and closes emphasis. */
    char *got = render_one("**foo  \n\nbar**");
    EXPECT_STR_EQ(got, BLD "foo  " OFF "\n\nbar**");
    free(got);
}

static void test_hard_break_before_fence_closes_emphasis(void)
{
    /* Same rule with a fence opener as the next line: emphasis closes before the fence rather than
     * being carried into the code block. */
    char *got = render_one("**foo  \n```\ncode\n```");
    EXPECT_STR_EQ(got, BLD "foo  " OFF "\n" DIM "code\n" OFF);
    free(got);
}

static void test_hard_break_blank_line(void)
{
    /* "\n\n" is a paragraph break — both \n's preserved. */
    char *got = render_one("foo\n\nbar");
    EXPECT_STR_EQ(got, "foo\n\nbar");
    free(got);
}

static void test_hard_break_blank_line_4_spaces(void)
{
    /* Whitespace-only line with 4+ spaces (past the 3-space marker cap) is still a blank line —
     * paragraph break preserved, not collapsed via soft-join. */
    char *got = render_one("foo\n    \nbar");
    EXPECT_STR_EQ(got, "foo\n\nbar");
    free(got);
}

static void test_hard_break_blank_line_with_tab(void)
{
    /* Whitespace-only line with a tab — same. */
    char *got = render_one("foo\n\t\nbar");
    EXPECT_STR_EQ(got, "foo\n\nbar");
    free(got);
}

static void test_soft_join_hash_no_space(void)
{
    /* `##not heading` is not a CommonMark heading (no space after the hash run). Soft-join the line
     * into the preceding prose instead of inserting a stray hard break. */
    char *got = render_one("foo\n##not heading");
    EXPECT_STR_EQ(got, "foo ##not heading");
    free(got);
}

static void test_line_start_hash_no_space(void)
{
    /* Same at actual line start with leading spaces — `  ##not` doesn't normalize the leading
     * spaces because it isn't a heading marker. Falls through to plain text. */
    char *got = render_one("  ##not heading");
    EXPECT_STR_EQ(got, "  ##not heading");
    free(got);
}

static void test_hard_break_list_marker(void)
{
    /* Next line starting with a list marker is a hard break. */
    char *got = render_one("foo\n* item");
    EXPECT_STR_EQ(got, "foo\n" BUL "item");
    free(got);
}

static void test_hard_break_dash_list(void)
{
    char *got = render_one("foo\n- item");
    EXPECT_STR_EQ(got, "foo\n" BUL "item");
    free(got);
}

static void test_hard_break_numbered_list(void)
{
    char *got = render_one("foo\n1. item");
    EXPECT_STR_EQ(got, "foo\n" DIM "1. " OFF "item");
    free(got);
}

static void test_hard_break_heading(void)
{
    char *got = render_one("foo\n## h\n");
    EXPECT_STR_EQ(got, "foo\n\n" BLD "h" OFF "\n");
    free(got);
}

static void test_hard_break_fence(void)
{
    /* Next line starting with ``` opens a fence — must be hard. */
    char *got = render_one("foo\n```\ncode\n```\n");
    EXPECT_STR_EQ(got, "foo\n" DIM "code\n" OFF);
    free(got);
}

static void test_soft_break_carries_bold(void)
{
    /* Bold style continues across a soft break — we don't close on soft \n the way we do on
     * hard. */
    char *got = render_one("**foo\nbar**");
    EXPECT_STR_EQ(got, BLD "foo bar" OFF);
    free(got);
}

static void test_soft_break_across_feeds(void)
{
    /* The \n at the boundary defers (couldn't see next line's first byte) and is decided on the
     * second feed. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 0, 0);
    md_feed(m, "foo\n", 4);
    md_feed(m, "bar", 3);
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    EXPECT_STR_EQ(s, "foo bar");
    free(s);
}

static void test_soft_break_paragraph_break_across_feeds(void)
{
    /* "\n" followed later by "\nbar" — the deferred \n combines with the next feed's leading \n
     * into a hard paragraph break. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 0, 0);
    md_feed(m, "foo\n", 4);
    md_feed(m, "\nbar", 4);
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    EXPECT_STR_EQ(s, "foo\n\nbar");
    free(s);
}

static void test_hard_break_indented_bullet_preserves_indent(void)
{
    /* Up to three spaces before a list marker keep it a list item, and the indent is preserved. */
    char *got = render_one("* parent\n  - child\n  - sibling");
    EXPECT_STR_EQ(got, BUL "parent\n  " BUL "child\n  " BUL "sibling");
    free(got);
}

static void test_hard_break_indented_bullet_no_parent(void)
{
    /* Same shape without a containing list — the indent is preserved and markers are prettified. */
    char *got = render_one("intro\n  - one\n  - two");
    EXPECT_STR_EQ(got, "intro\n  " BUL "one\n  " BUL "two");
    free(got);
}

static void test_hard_break_indented_heading(void)
{
    /* `  ## sub` is still a heading. The leading spaces are dropped (CommonMark equivalence) so the
     * heading renders as bold. */
    char *got = render_one("preamble\n  ## sub\nbody");
    EXPECT_STR_EQ(got, "preamble\n\n" BLD "sub" OFF "\n\nbody");
    free(got);
}

static void test_hard_break_indented_fence(void)
{
    /* Indented fence opener — same equivalence. */
    char *got = render_one("intro\n  ```\ncode\n```\n");
    EXPECT_STR_EQ(got, "intro\n" DIM "code\n" OFF);
    free(got);
}

static void test_code_fence_indented_closer_closes(void)
{
    /* In a list item, a fence's indented closer still closes, so the dim region ends with the
     * block. */
    char *got = render_one("  ```\n  code line\n  ```\n  after");
    EXPECT_STR_EQ(got, DIM "  code line\n" OFF "  after");
    free(got);
}

static void test_code_fence_indented_closer_at_eof(void)
{
    /* Indented closer with no trailing newline: md_flush must recognize it (skipping up to 3
     * leading spaces like the streaming path) and consume it, not emit it as dim content. */
    char *got = render_one("  ```\n  code\n  ```");
    EXPECT_STR_EQ(got, DIM "  code\n" OFF);
    free(got);
}

static void test_soft_join_4_leading_spaces_not_marker(void)
{
    /* 4+ leading spaces falls outside the CommonMark "indented block marker" allowance — it's an
     * indented code block in CommonMark, but we don't support that. Soft-join eats the
     * whitespace. */
    char *got = render_one("intro\n    - looks like marker");
    EXPECT_STR_EQ(got, "intro - looks like marker");
    free(got);
}

static void test_line_start_indented_heading(void)
{
    /* Up to three spaces before a heading at a line start are ignored. */
    char *got = render_one("  ## h\nbody");
    EXPECT_STR_EQ(got, BLD "h" OFF "\n\nbody");
    free(got);
}

static void test_line_start_indented_fence(void)
{
    char *got = render_one("  ```\ncode\n```\n");
    EXPECT_STR_EQ(got, DIM "code\n" OFF);
    free(got);
}

static void test_line_start_indented_thematic(void)
{
    /* Thematic breaks are CommonMark-equivalent under leading spaces — the marker line is
     * normalized and rendered as a divider. */
    char *got = render_one("  ---\nbody");
    EXPECT_STR_EQ(got, HRULE "\nbody");
    free(got);
}

static void test_line_start_indented_after_blank(void)
{
    /* `intro\n\n  ```\n…` — fence after blank line at line start with leading spaces. Same path. */
    char *got = render_one("intro\n\n  ```\ncode\n```\n");
    EXPECT_STR_EQ(got, "intro\n\n" DIM "code\n" OFF);
    free(got);
}

static void test_line_start_indented_bullet_preserves(void)
{
    /* Bullets are NOT normalized — leading spaces stay so nested lists keep their visual indent
     * even when arriving at line start. The marker is prettified to a dim bullet. */
    char *got = render_one("  - item");
    EXPECT_STR_EQ(got, "  " BUL "item");
    free(got);
}

static void test_hard_break_blockquote(void)
{
    char *got = render_one("intro\n> first quote line\n> second quote line\nback to prose");
    EXPECT_STR_EQ(got, "intro\n" DIM "> " OFF "first quote line\n" DIM "> " OFF
                       "second quote line\nback to prose");
    free(got);
}

static void test_blockquote_markers_dim_in_source_form(void)
{
    const char *in = "> > nested\n>\n>>tight\n>\ttab";
    const char *want =
        DIM "> > " OFF "nested\n" DIM ">" OFF "\n" DIM ">>" OFF "tight\n" DIM ">    " OFF "tab";
    char *got = render_one(in);
    EXPECT_STR_EQ(got, want);
    free(got);
    got = render_bytewise(in, 0);
    EXPECT_STR_EQ(got, want);
    free(got);
}

static void test_hard_break_blockquote_preserves_continuation_indent(void)
{
    /* A line after a `>` blockquote may have its own indent that we should preserve — the
     * `cur_line_is_block` hard-break path doesn't normalize leading spaces because no marker
     * matched. */
    char *got = render_one("> quote\n  continuation");
    EXPECT_STR_EQ(got, DIM "> " OFF "quote\n  continuation");
    free(got);
}

static void test_hard_break_table_preserves_continuation_indent(void)
{
    /* Same for tables — a line after a `|` row preserves its indent rather than being flattened. */
    char *got = render_one("| cell |\n  continuation");
    EXPECT_STR_EQ(got, "| cell |\n  continuation");
    free(got);
}

static void test_hard_break_thematic_dashes(void)
{
    /* `---` / `***` / `___` is a thematic break — rendered as a dim divider on its own line. */
    char *got = render_one("section\n---\nnext bit");
    EXPECT_STR_EQ(got, "section\n" HRULE "\nnext bit");
    free(got);
}

static void test_hard_break_thematic_stars(void)
{
    char *got = render_one("section\n***\nnext bit");
    EXPECT_STR_EQ(got, "section\n" HRULE "\nnext bit");
    free(got);
}

static void test_hard_break_setext_h1_underline(void)
{
    /* `=====` setext h1 underline — we don't render setext headings specially, but the underline
     * must stay on its own line. */
    char *got = render_one("Heading\n=====\nbody");
    EXPECT_STR_EQ(got, "Heading\n=====\nbody");
    free(got);
}

static void test_hard_break_spaced_thematic_underscores(void)
{
    /* CommonMark allows whitespace between thematic markers: `_ _ _` is a thematic break — rendered
     * as a divider. */
    char *got = render_one("section\n_ _ _\nnext");
    EXPECT_STR_EQ(got, "section\n" HRULE "\nnext");
    free(got);
}

static void test_hard_break_spaced_thematic_stars(void)
{
    /* `* * *` is recognized as a thematic break (spaced markers with 3+ instances) and rendered as
     * a divider. */
    char *got = render_one("section\n* * *\nnext");
    EXPECT_STR_EQ(got, "section\n" HRULE "\nnext");
    free(got);
}

static void test_hard_break_thematic_underscores(void)
{
    char *got = render_one("section\n___\nnext bit");
    EXPECT_STR_EQ(got, "section\n" HRULE "\nnext bit");
    free(got);
}

static void test_soft_join_double_dash_is_not_thematic(void)
{
    /* `--flag` (only two dashes) is prose — should soft-join. The thematic check requires three of
     * the same char. */
    char *got = render_one("use\n--verbose for more");
    EXPECT_STR_EQ(got, "use --verbose for more");
    free(got);
}

static void test_hard_break_plus_bullet(void)
{
    char *got = render_one("intro\n+ alpha\n+ beta");
    EXPECT_STR_EQ(got, "intro\n" BUL "alpha\n" BUL "beta");
    free(got);
}

static void test_hard_break_numbered_paren(void)
{
    /* `N)` numbered list marker, alongside `N.`. */
    char *got = render_one("intro\n1) alpha\n2) beta");
    EXPECT_STR_EQ(got, "intro\n" DIM "1) " OFF "alpha\n" DIM "2) " OFF "beta");
    free(got);
}

static void test_hard_break_table_row(void)
{
    /* Without wrapping, a table lays out at its natural column widths. */
    const char *in = "| Tool | Does |\n|---|---|\n| read | Read files |\n| bash | Run shell |";
    char *got = render_one(in);
    const char *want = BLD "Tool" OFF " " DIM "\xe2\x94\x82" OFF " " BLD "Does" OFF "\n" DIM
                           "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
                           "\xe2\x94\xbc"
                           "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
                           "\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80\xe2\x94\x80"
                           "\xe2\x94\x80" OFF "\n"
                           "read " DIM "\xe2\x94\x82" OFF " Read files\n"
                           "bash " DIM "\xe2\x94\x82" OFF " Run shell\n";
    EXPECT_STR_EQ(got, want);
    free(got);
}

static void test_code_fence_no_soft_join(void)
{
    /* Inside a code fence, \n stays \n — fences are verbatim. */
    char *got = render_one("```\nline1\nline2\n```\n");
    EXPECT_STR_EQ(got, DIM "line1\nline2\n" OFF);
    free(got);
}

/* ---------- mixed snippet from real session ---------- */

static void test_real_world_paragraph(void)
{
    /* Compact slice that exercises bold, inline code, em dash, plain text. */
    const char *in = "I'm **hax**, with `read` and `bash` tools.";
    char *got = render_one(in);
    const char *want =
        "I'm " BLD "hax" OFF ", with " CODE "read" CODE_OFF " and " CODE "bash" CODE_OFF " tools.";
    EXPECT_STR_EQ(got, want);
    free(got);
}

/* ---------- wrap mode ---------- */

/* Return what a terminal shows for a byte stream, resolving the cursor-back (CSI nD) and erase (CSI
 * K) sequences retro-wrap emits; other escapes pass through at the row's end. With cols <= 0 rows
 * are unbounded. With cols > 0 a glyph in the last column leaves the cursor on it until the next
 * glyph wraps, as xterm's deferred autowrap does, so a cursor-back then lands one cell further
 * left. Each codepoint takes one cell. */
static char *interpret_terminal(const char *in, int cols)
{
    struct buf out;
    buf_init(&out);
    size_t in_len = strlen(in);

    /* Generous fixed-size scratch — tests stay well within these. */
    char row[8192];
    size_t row_len = 0;
    size_t cell_off[4096];
    size_t n_cells = 0;
    size_t cursor = 0;
    int phantom = 0;

    size_t i = 0;
    while (i < in_len) {
        unsigned char c = (unsigned char)in[i];

        if (c == '\n') {
            buf_append(&out, row, row_len);
            buf_append(&out, "\n", 1);
            row_len = 0;
            n_cells = 0;
            cursor = 0;
            phantom = 0;
            i++;
            continue;
        }

        if (c == 0x1b && i + 1 < in_len && in[i + 1] == '[') {
            /* Parse CSI: digits up to a final byte in 0x40-0x7E. */
            size_t p = i + 2;
            int n = 0;
            int has_num = 0;
            while (p < in_len && in[p] >= '0' && in[p] <= '9') {
                n = n * 10 + (in[p] - '0');
                has_num = 1;
                p++;
            }
            if (p >= in_len || (unsigned char)in[p] < 0x40 || (unsigned char)in[p] > 0x7E) {
                /* Malformed — treat as literal byte and move on. */
                row[row_len++] = (char)c;
                i++;
                continue;
            }
            char final = in[p];
            if (final == 'D') {
                int back = has_num ? n : 1;
                if (back > (int)cursor)
                    back = (int)cursor;
                cursor -= (size_t)back;
                phantom = 0; /* cursor move resolves the pending wrap */
                i = p + 1;
                continue;
            }
            if (final == 'K') {
                if (cursor < n_cells) {
                    row_len = cell_off[cursor];
                    n_cells = cursor;
                }
                i = p + 1;
                continue;
            }
            /* SGR or another CSI passes through: retro-wrap moves the cursor only at the row's end,
             * so appending keeps escapes beside their cells. */
            size_t seq_len = p - i + 1;
            memcpy(row + row_len, in + i, seq_len);
            row_len += seq_len;
            i = p + 1;
            continue;
        }

        /* Visible byte. UTF-8 continuation bytes don't bump the cell count — they extend the byte
         * range of the prior cell. */
        int is_continuation = (c & 0xC0) == 0x80;
        if (!is_continuation) {
            /* Deferred autowrap: a glyph at the phantom column or past the edge wraps first. */
            if (cols > 0 && (phantom || (int)cursor >= cols)) {
                buf_append(&out, row, row_len);
                buf_append(&out, "\n", 1);
                row_len = 0;
                n_cells = 0;
                cursor = 0;
                phantom = 0;
            }
            cell_off[n_cells] = row_len;
            n_cells++;
            row[row_len++] = (char)c;
            /* Filling the last column sets the phantom and pins the cursor on it (libvterm leaves
             * pos.col un-advanced); a later CSI nD then counts back from there. */
            if (cols > 0 && (int)n_cells >= cols) {
                phantom = 1;
                cursor = n_cells - 1;
            } else {
                cursor = n_cells;
            }
            i++;
            continue;
        }
        row[row_len++] = (char)c;
        i++;
    }

    buf_append(&out, row, row_len);
    return buf_steal(&out);
}

/* Render with wrapping at `wrap_width`, then resolve the stream as a terminal shows it, so tests
 * assert what users see rather than retro-wrap's cursor movement. */
static char *render_wrap(const char *input, int wrap_width)
{
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, wrap_width, 0);
    md_feed(m, input, strlen(input));
    md_flush(m);
    md_free(m);
    char *raw = buf_steal(&out);
    char *visible = interpret_terminal(raw ? raw : "", 0);
    free(raw);
    return visible;
}

/* Strip every space and newline so two renderings can be compared for dropped/added glyphs
 * regardless of where the wrap engine placed line breaks (break-spaces are legitimately
 * dropped). */
static char *strip_ws(const char *s)
{
    char *out = xmalloc(strlen(s) + 1);
    size_t j = 0;
    for (const char *p = s; *p; p++)
        if (*p != ' ' && *p != '\n')
            out[j++] = *p;
    out[j] = 0;
    return out;
}

/* Strip CSI escapes, spaces, and newlines, to compare rendered content with expected glyphs. */
static char *strip_ansi_ws(const char *s)
{
    size_t len = strlen(s);
    /* Output is at most len bytes (stripping only removes). */
    char *out = xmalloc(len + 1);
    size_t j = 0;
    for (size_t i = 0; i < len;) {
        unsigned char c = (unsigned char)s[i];
        if (c == ' ' || c == '\n') {
            i++;
            continue;
        }
        /* ANSI CSI: \x1b[ ... <final byte in 0x40-0x7E> */
        if (c == 0x1b && i + 1 < len && s[i + 1] == '[') {
            size_t p = i + 2;
            while (p < len && (unsigned char)s[p] >= 0x20 && (unsigned char)s[p] < 0x40)
                p++;
            if (p < len && (unsigned char)s[p] >= 0x40 && (unsigned char)s[p] <= 0x7e)
                p++;
            i = p;
            continue;
        }
        out[j++] = (char)c;
        i++;
    }
    out[j] = 0;
    return out;
}

/* The expected content of a list-item input: its marker as rendered (a bullet glyph, or the number
 * and delimiter as written), with whitespace stripped. */
static char *expected_list_content(const char *input)
{
    const char *p = input;
    /* Skip leading spaces. */
    while (*p == ' ')
        p++;
    char buf[256];
    size_t n = 0;
    /* Unordered bullet: replace marker with bullet glyph (no leading spaces). */
    if ((*p == '-' || *p == '*' || *p == '+') && p[1] == ' ') {
        /* bullet glyph U+2022 = \xe2\x80\xa2 */
        buf[n++] = '\xe2';
        buf[n++] = '\x80';
        buf[n++] = '\xa2';
        p += 2; /* skip marker + space */
    } else if (*p >= '0' && *p <= '9') {
        /* Ordered: keep digits + delimiter verbatim. */
        while (*p >= '0' && *p <= '9')
            buf[n++] = *p++;
        if (*p == '.' || *p == ')')
            buf[n++] = *p++;
        if (*p == ' ')
            p++; /* skip the space */
    }
    /* Append the item content. */
    while (*p)
        buf[n++] = *p++;
    buf[n] = 0;
    return strip_ws(buf);
}

/* Render at wrap_width and replay through a physical terminal of the given width (phantom-aware —
 * see interpret_terminal's cols > 0 path). */
static char *render_wrap_phantom(const char *input, int wrap_width, int term_cols)
{
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, wrap_width, 0);
    md_feed(m, input, strlen(input));
    md_flush(m);
    md_free(m);
    char *raw = buf_steal(&out);
    char *visible = interpret_terminal(raw ? raw : "", term_cols);
    free(raw);
    return visible;
}

/* Reserving the last column (wrap_width = term_cols - 1, as md_cols does) keeps retro-wrap off
 * the phantom column, so no glyph drops on a deferred-autowrap terminal, down to a 20-column
 * sidebar. */
static void test_wrap_phantom_reserves_last_column(void)
{
    const char *in = "I'm hax, a minimalist coding assistant designed to help you "
                     "with your code and environment management.";
    for (int cols = 20; cols <= 64; cols++) {
        char *vis = render_wrap_phantom(in, cols - 1, cols);
        char *a = strip_ws(vis), *b = strip_ws(in);
        EXPECT_STR_EQ(a, b);
        free(a);
        free(b);
        free(vis);
    }
}

/* The same holds for list-item continuation rows: each marker's hanging indent still wraps one cell
 * inside the edge and loses no glyph. */
static void test_wrap_phantom_list_reserves_last_column(void)
{
    const char *items[] = {
        "- alpha bravo charlie delta echo foxtrot golf hotel india juliet",
        "1. alpha bravo charlie delta echo foxtrot golf hotel india juliet",
        "  * alpha bravo charlie delta echo foxtrot golf hotel india juliet",
    };
    for (size_t k = 0; k < sizeof(items) / sizeof(items[0]); k++) {
        char *expected = expected_list_content(items[k]);
        for (int cols = 20; cols <= 64; cols++) {
            char *vis = render_wrap_phantom(items[k], cols - 1, cols);
            char *a = strip_ansi_ws(vis);
            EXPECT_STR_EQ(a, expected);
            free(a);
            free(vis);
        }
        free(expected);
    }
}

/* Filling the physical last column under deferred autowrap drops the character before a wrap's
 * break-space, which is why md_cols reserves that column. */
static void test_wrap_phantom_last_column_drops_char(void)
{
    char *vis = render_wrap_phantom("alpha bravo charlie delta echo foxtrot golf", 20, 20);
    char *a = strip_ws(vis), *b = strip_ws("alphabravocharliedeltaechofoxtrotgolf");
    EXPECT(strcmp(a, b) != 0);
    free(a);
    free(b);
    free(vis);
}

static void test_wrap_disabled_byte_exact(void)
{
    /* A width of 0 disables wrapping. */
    char *got = render_wrap("foo bar baz qux quux", 0);
    EXPECT_STR_EQ(got, "foo bar baz qux quux");
    free(got);
}

static void test_wrap_long_paragraph(void)
{
    /* 30-cell budget; full input is 39 cells. Break lands at the last space at or before col 30
     * (the space after "amet,"). */
    char *got = render_wrap("Lorem ipsum dolor sit amet, consectetur", 30);
    EXPECT_STR_EQ(got, "Lorem ipsum dolor sit amet,\nconsectetur");
    free(got);
}

static void test_wrap_multiple_breaks(void)
{
    /* Three breaks at a 12-cell budget. */
    char *got = render_wrap("one two three four five six seven", 12);
    EXPECT_STR_EQ(got, "one two\nthree four\nfive six\nseven");
    free(got);
}

static void test_wrap_under_budget_unchanged(void)
{
    char *got = render_wrap("short text", 80);
    EXPECT_STR_EQ(got, "short text");
    free(got);
}

static void test_wrap_long_word_overflow(void)
{
    /* A single word longer than the budget — long-word fallback emits the row as-is (over budget)
     * and continues on the next row. */
    char *got = render_wrap("supercalifragilistic foo", 10);
    /* "supercalifragilistic" is 20 cells, no break possible. After emitting, " foo" follows in the
     * next row. */
    EXPECT_STR_EQ(got, "supercalifragilistic\nfoo");
    free(got);
}

static void test_wrap_list_indent(void)
{
    /* Bullet list: continuation row indents under the marker. The marker ("• ") is 2 cells, so
     * continuation rows carry a 2-cell hanging indent and wrap at wrap_width (20) like the first
     * row. */
    char *got = render_wrap("* alpha beta gamma delta epsilon zeta", 20);
    EXPECT_STR_EQ(got, BUL "alpha beta gamma\n  delta epsilon zeta");
    free(got);
}

static void test_wrap_numbered_list_indent(void)
{
    /* "1. " marker is 3 cells, so continuation indent is 3. */
    char *got = render_wrap("1. alpha beta gamma delta epsilon", 20);
    EXPECT_STR_EQ(got, DIM "1. " OFF "alpha beta gamma\n   delta epsilon");
    free(got);
}

static void test_wrap_nested_bullet_hanging_indent(void)
{
    /* A nested item's continuation rows indent under its own content column, within wrap_width. */
    const char *in = "* parent\n  - child alpha beta gamma delta epsilon zeta";
    char *got = render_wrap(in, 22);
    EXPECT_STR_EQ(got, BUL "parent\n"
                           "  " BUL "child alpha beta\n"
                           "    gamma delta\n"
                           "    epsilon zeta");
    free(got);
}

static void test_wrap_long_numbered_marker_indent(void)
{
    /* 4-digit marker "1000. " is 6 cells. Continuation rows must indent under the content column,
     * not collapse to 0. */
    char *got = render_wrap("1000. alpha beta gamma delta epsilon zeta", 24);
    EXPECT_STR_EQ(got, DIM "1000. " OFF "alpha beta gamma\n      delta epsilon zeta");
    free(got);
}

static void test_wrap_dash_list_indent(void)
{
    char *got = render_wrap("- alpha beta gamma delta epsilon", 20);
    EXPECT_STR_EQ(got, BUL "alpha beta gamma\n  delta epsilon");
    free(got);
}

static void test_wrap_soft_join_then_wrap(void)
{
    /* Model emitted narrow lines; the soft-join collapses them to a paragraph and the wrap layer
     * re-flows at our width. */
    char *got = render_wrap("alpha beta\ngamma delta\nepsilon zeta", 20);
    EXPECT_STR_EQ(got, "alpha beta gamma\ndelta epsilon zeta");
    free(got);
}

static void test_wrap_preserves_hard_break(void)
{
    /* A blank line between paragraphs is hard — no merging. */
    char *got = render_wrap("foo bar baz\n\nqux quux", 30);
    EXPECT_STR_EQ(got, "foo bar baz\n\nqux quux");
    free(got);
}

static void test_wrap_skips_code_fence(void)
{
    /* Code fences pass content through verbatim, without wrapping. */
    const char *in = "```\nthis is a deliberately long code line that exceeds the budget\n```\n";
    char *got = render_wrap(in, 20);
    const char *want = DIM "this is a deliberately long code line that exceeds the budget\n" OFF;
    EXPECT_STR_EQ(got, want);
    free(got);
}

static void test_wrap_carries_bold_across_break(void)
{
    /* Bold opens before the first row and closes after the second; SGR persists across the inserted
     * newline. */
    char *got = render_wrap("**alpha beta gamma delta**", 15);
    /* Break lands after "alpha beta" (10 cells in bold). Continuation has "gamma delta" with bold
     * still on; closer follows. */
    EXPECT_STR_EQ(got, BLD "alpha beta\ngamma delta" OFF);
    free(got);
}

static void test_wrap_inline_code_breaks_at_space(void)
{
    /* Inline code may break at a space; its color carries across the newline. */
    char *got = render_wrap("foo `code with spaces` bar baz", 15);
    EXPECT_STR_EQ(got, "foo " CODE "code with\nspaces" CODE_OFF " bar baz");
    free(got);
}

static void test_wrap_multibyte_codepoints(void)
{
    /* Width is measured in cells, not bytes: "héllo wörld" takes 11 cells in 13 bytes. */
    char *got = render_wrap("h\xC3\xA9llo w\xC3\xB6rld", 11);
    EXPECT_STR_EQ(got, "h\xC3\xA9llo w\xC3\xB6rld");
    free(got);
    got = render_wrap("h\xC3\xA9llo w\xC3\xB6rld", 8);
    EXPECT_STR_EQ(got, "h\xC3\xA9llo\nw\xC3\xB6rld");
    free(got);
}

static void test_wrap_soft_wrapped_list_item(void)
{
    /* A list item with a soft break folds into one line and rewraps under its bullet. */
    char *got = render_wrap("* alpha beta gamma delta\nepsilon zeta eta theta iota", 20);
    EXPECT_STR_EQ(got, BUL "alpha beta gamma\n  delta epsilon zeta\n  eta theta iota");
    free(got);
}

static void test_soft_join_indented_continuation(void)
{
    /* An item's indented continuation line soft-joins with exactly one space. Wrapping is off so
     * the join shows as is. */
    const char *in = "* list item\n  indented continuation\n* another item\n  another indent";
    char *got = render_one(in);
    EXPECT_STR_EQ(got, BUL "list item indented continuation\n" BUL "another item another indent");
    free(got);
}

static void test_wrap_indented_continuation_reflows(void)
{
    /* Same input, wrap enabled at 22 cells: each item joins into a single logical line, then
     * re-flows with hanging indent 2. */
    const char *in = "* list item\n  indented continuation\n* another item\n  another indent";
    char *got = render_wrap(in, 22);
    EXPECT_STR_EQ(got, BUL "list item indented\n"
                           "  continuation\n" BUL "another item another\n"
                           "  indent");
    free(got);
}

static void test_wrap_blank_line_continuation_indents(void)
{
    /* A continuation paragraph after a blank line takes its indent as the hanging indent. */
    const char *in =
        "- header\n\n  continuation body long enough to wrap onto a second row here ok";
    char *got = render_wrap(in, 24);
    EXPECT_STR_EQ(got, BUL "header\n"
                           "\n"
                           "  continuation body long\n"
                           "  enough to wrap onto a\n"
                           "  second row here ok");
    free(got);
}

static void test_wrap_code_fence_in_list_item(void)
{
    /* A list item with an indented fenced block: the fence opens and closes cleanly, and the
     * trailing line renders normally. */
    const char *in = "- item\n\n  ```\n  code\n  ```\n  after text";
    char *got = render_wrap(in, 40);
    EXPECT_STR_EQ(got, BUL "item\n"
                           "\n" DIM "  code\n" OFF "  after text");
    free(got);
}

/* ---------- tables ---------- */

static void test_table_buffering_is_feed_split_invariant(void)
{
    /* A table can't be laid out until every row is seen, so it's buffered across feeds. The result
     * must be identical however the bytes are chunked — feed byte-by-byte and compare to the
     * single-feed render. */
    const char *in = "| Name | Age |\n|---|---|\n| Bob | 30 |\n| Alice | 7 |";
    char *whole = render_wrap(in, 40);
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 40, 0);
    for (size_t i = 0; i < strlen(in); i++)
        md_feed(m, in + i, 1);
    md_flush(m);
    md_free(m);
    char *chunked = buf_steal(&out);
    EXPECT_STR_EQ(chunked ? chunked : "", whole);
    free(chunked);
    free(whole);
}

static void test_table_cell_inline_styles(void)
{
    /* Cells render inline styles, and column widths count visible glyphs, not markers or
     * escapes. */
    const char *in = "| Col | Note |\n|---|---|\n| a | **bold** x |\n| bb | `code` |";
    char *got = render_wrap(in, 40);
    EXPECT_STR_EQ(got, BLD "Col" OFF TSEP BLD "Note" OFF
                           "\n" DIM HL HL HL HL CR HL HL HL HL HL HL HL OFF "\n"
                           "a  " TSEP BLD "bold" OFF " x\n"
                           "bb " TSEP CODE "code" CODE_OFF "\n");
    free(got);
}

static void test_em_dash_in_table_cell_keeps_alignment(void)
{
    /* Cell widths are measured after inline rendering, so the spaced dash widens the column
     * instead of pushing the separator out of line. */
    const char *in = "| Col | Note |\n|---|---|\n| a" EMD "b | x |\n| bb | y |";
    char *got = render_wrap(in, 40);
    EXPECT_STR_EQ(got, BLD "Col" OFF "  " TSEP BLD "Note" OFF
                           "\n" DIM HL HL HL HL HL HL CR HL HL HL HL HL OFF "\n"
                           "a " EMD " b" TSEP "x\n"
                           "bb   " TSEP "y\n");
    free(got);
}

static void test_table_cell_block_markers_stay_literal(void)
{
    /* Cells are inline contexts, so leading block markers stay literal. */
    const char *in = "| # H | - x |\n|---|---|\n| --- | a |";
    char *got = render_wrap(in, 40);
    EXPECT_STR_EQ(got, BLD "# H" OFF TSEP BLD "- x" OFF "\n" DIM HL HL HL HL CR HL HL HL HL OFF "\n"
                           "---" TSEP "a\n");
    free(got);
}

static void test_table_header_cell_inline_bold_stays_bold(void)
{
    /* An inner bold span in a header cell does not end the header's bold. */
    const char *in = "| A **B** C | V |\n|---|---|\n| 1 | 2 |";
    char *got = render_wrap(in, 40);
    EXPECT_STR_EQ(got, BLD "A B C" OFF TSEP BLD "V" OFF "\n" DIM HL HL HL HL HL HL CR HL HL OFF "\n"
                           "1    " TSEP "2\n");
    free(got);
}

static void test_table_header_only_eof_no_newline(void)
{
    /* A header + delimiter with no trailing newline stays deferred until md_flush resolves the
     * complete pair at EOF. */
    const char *in = "| A | B |\n|---|---|";
    char *got = render_wrap(in, 40);
    EXPECT_STR_EQ(got, BLD "A" OFF TSEP BLD "B" OFF "\n" DIM HL HL CR HL HL OFF "\n");
    free(got);
}

static void test_table_rejected_eof_row_stays_literal(void)
{
    /* A final non-row rejected by table collection is lossless fallback, not Markdown input. */
    char *got = render_one("| H |\n|---|\n*+ ```");
    EXPECT_STR_EQ(got, BLD "H" OFF "\n" DIM HL OFF "\n*+ ```");
    free(got);
}

static void test_table_long_streamed_row_no_leak(void)
{
    /* A body row longer than the parser tail cap must remain whole while table collection is
     * active, with no prose emitted ahead of it. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 40, 0);
    md_feed(m, "| H |\n|---|\n", 12);
    char *row = xmalloc(9000);
    row[0] = '|';
    row[1] = ' ';
    memset(row + 2, 'a', 8990);
    row[8992] = ' ';
    row[8993] = '|';
    md_feed(m, row, 8994); /* 9 KB row, no newline yet */
    md_feed(m, "\n", 1);
    md_flush(m);
    md_free(m);
    char *got = buf_steal(&out);
    /* Output begins with the rendered table (reflow bullet's dim), not leaked 'aaaa' prose, and the
     * cell content survives. */
    EXPECT(got && strncmp(got, DIM, strlen(DIM)) == 0);
    EXPECT(got && strstr(got, "aaaaaaaaaaaaaaaaaaaa") != NULL);
    free(got);
    free(row);
}

static void test_table_oversized_inprogress_row_bails(void)
{
    /* A newline-less row beyond the table cap must bail the buffered block to verbatim output and
     * leave collection mode. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 40, 0);
    md_feed(m, "| H |\n|---|\n", 12);
    size_t big = 70000; /* > TABLE_MAX_BYTES (64 KiB) */
    char *row = xmalloc(big);
    row[0] = '|';
    row[1] = ' ';
    memset(row + 2, 'a', big - 4);
    row[big - 2] = ' ';
    row[big - 1] = '|';
    md_feed(m, row, big); /* no newline — would otherwise buffer unbounded */
    md_feed(m, "\n", 1);
    md_flush(m);
    md_free(m);
    char *got = buf_steal(&out);
    EXPECT(got && strstr(got, "| H |") != NULL); /* verbatim header, not a formatted grid */
    free(got);
    free(row);
}

static void test_table_oversized_complete_row_passes_through(void)
{
    /* A complete row rejected by table collection must fall through the parser without loss. */
    size_t big = 70000; /* > TABLE_MAX_BYTES (64 KiB) */
    size_t cap = big + 64;
    char *in = xmalloc(cap);
    int p = snprintf(in, cap, "| H |\n|---|\n| ");
    memset(in + p, 'a', big);
    p += (int)big;
    p += snprintf(in + p, cap - (size_t)p, " |\n");

    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 40, 0);
    md_feed(m, in, (size_t)p);
    md_flush(m);
    md_free(m);
    char *got = buf_steal(&out);
    EXPECT(got && strncmp(got, BLD, strlen(BLD)) == 0);
    EXPECT(got && strstr(got, "| aaaaaaaaaaaaaaaaaaaa") != NULL);

    free(got);
    free(in);
}

static void test_table_oversized_header_passes_through(void)
{
    /* A header rejected by the table probe must remain ordinary parser output. */
    size_t big = 70000; /* > TABLE_MAX_BYTES (64 KiB) */
    size_t cap = big + 64;
    char *in = xmalloc(cap);
    int p = snprintf(in, cap, "| ");
    memset(in + p, 'H', big);
    p += (int)big;
    p += snprintf(in + p, cap - (size_t)p, " |\n|---|\n| x |\n");

    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 40, 0);
    md_feed(m, in, (size_t)p);
    md_flush(m);
    md_free(m);
    char *got = buf_steal(&out);
    EXPECT(got && strncmp(got, "| HHHHHHHHHHHHHHHHHHHH", 22) == 0);
    EXPECT(got && strstr(got, "| x |\n") != NULL);

    free(got);
    free(in);
}

static void test_table_eof_over_cap_row_passes_through(void)
{
    /* A final row left in the tail by table finish must still be emitted at flush. */
    size_t row = 60000;
    size_t last = 10000;
    size_t cap = row + last + 64;
    char *in = xmalloc(cap);
    int p = snprintf(in, cap, "| H |\n|---|\n| ");
    memset(in + p, 'a', row);
    p += (int)row;
    p += snprintf(in + p, cap - (size_t)p, " |\n| ");
    memset(in + p, 'b', last);
    p += (int)last;
    p += snprintf(in + p, cap - (size_t)p, " |");

    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 40, 0);
    md_feed(m, in, (size_t)p);
    md_flush(m);
    md_free(m);
    char *got = buf_steal(&out);
    EXPECT(got && strstr(got, "| bbbbbbbbbbbbbbbbbbbb") != NULL);

    free(got);
    free(in);
}

static void test_table_reflow_value_keeps_bold_across_wrap(void)
{
    /* A bold cell span that wraps must re-assert bold from the table replay into the wrapper's
     * continuation row. */
    const char *in = "| K | V |\n|---|---|\n| k | **alpha beta**gammazz delta |";
    char *got = render_wrap(in, 18);
    char *vis = interpret_terminal(got, 0);
    /* Bold is restored ahead of the continuation indent, whose cells it cannot mark. */
    EXPECT(strstr(vis, BLD "  beta" OFF) != NULL);
    free(vis);
    free(got);
}

/* ---------- bare URL links ---------- */

static void test_link_bare_url_styled(void)
{
    char *got = render_one("see https://example.com now");
    EXPECT_STR_EQ(got, "see " URL("https://example.com") " now");
    free(got);
}

static void test_link_http_scheme(void)
{
    char *got = render_one("http://example.org");
    EXPECT_STR_EQ(got, URL("http://example.org"));
    free(got);
}

static void test_link_ends_at_eof(void)
{
    char *got = render_one("go https://example.com");
    EXPECT_STR_EQ(got, "go " URL("https://example.com"));
    free(got);
}

static void test_link_trailing_punctuation_stays_prose(void)
{
    char *got = render_one("read https://example.com/docs.");
    EXPECT_STR_EQ(got, "read " URL("https://example.com/docs") ".");
    free(got);
}

static void test_link_balanced_paren_kept_wrapping_paren_trimmed(void)
{
    char *got = render_one("(https://en.wikipedia.org/wiki/Foo_(bar))");
    EXPECT_STR_EQ(got, "(" URL("https://en.wikipedia.org/wiki/Foo_(bar)") ")");
    free(got);
}

static void test_link_scheme_case_insensitive(void)
{
    char *got = render_one("see HTTPS://EXAMPLE.COM/Path or Http://x.org");
    EXPECT_STR_EQ(got, "see " URL("HTTPS://EXAMPLE.COM/Path") " or " URL("Http://x.org"));
    free(got);
}

static void test_link_balanced_brackets_kept_wrapping_brackets_trimmed(void)
{
    char *got = render_one("[https://example.com] then https://x.com/a[0] then http://[::1]:8/x");
    EXPECT_STR_EQ(got, "[" URL("https://example.com") "] then " URL(
                           "https://x.com/a[0]") " then " URL("http://[::1]:8/x"));
    free(got);
}

static void test_link_balanced_braces_kept_wrapping_braces_trimmed(void)
{
    char *got = render_one("{https://example.com} vs https://api.example.com/users/{id}");
    EXPECT_STR_EQ(got,
                  "{" URL("https://example.com") "} vs " URL("https://api.example.com/users/{id}"));
    free(got);
}

static void test_link_stops_at_backtick(void)
{
    char *got = render_one("https://example.com`code`");
    EXPECT_STR_EQ(got, URL("https://example.com") CODE "code" CODE_OFF);
    free(got);
}

static void test_link_underscores_are_not_emphasis(void)
{
    char *got = render_one("https://x.com/a_b_c ok");
    EXPECT_STR_EQ(got, URL("https://x.com/a_b_c") " ok");
    free(got);
}

static void test_link_inside_bold(void)
{
    char *got = render_one("**see https://x.com**");
    EXPECT_STR_EQ(got, BLD "see " URL("https://x.com") OFF);
    free(got);
}

static void test_link_scheme_only_stays_prose(void)
{
    char *got = render_one("https:// and http:// alone");
    EXPECT_STR_EQ(got, "https:// and http:// alone");
    free(got);
}

static void test_link_inline_dims_syntax(void)
{
    char *got = render_one("see [the docs](https://x.com/a) now");
    EXPECT_STR_EQ(got, "see " DIM "[" OFF "the docs" DIM "](" OFF URL("https://x.com/a") DIM
                  ")" OFF " now");
    free(got);
}

static void test_link_inline_label_keeps_styles(void)
{
    char *got = render_one("[`code` **b** a\\]b](https://w.org)");
    EXPECT_STR_EQ(got, DIM "[" OFF CODE "code" CODE_OFF " " BLD "b" OFF " a]b" DIM
                           "](" OFF URL("https://w.org") DIM ")" OFF);
    free(got);
}

static void test_link_brackets_without_target_stay_literal(void)
{
    char *got = render_one("arr[0] and [b] c");
    EXPECT_STR_EQ(got, "arr[0] and [b] c");
    free(got);
}

static void test_link_file_label_naming_it_shows_reference(void)
{
    char *got = render_one("[docs/configuration.md](./docs/configuration.md) and "
                           "[realtime.rs:31\xe2\x80\x93"
                           "54](codex-rs/tui/realtime.rs)");
    EXPECT_STR_EQ(got, CODE "docs/configuration.md" CODE_OFF " and " CODE
                            "codex-rs/tui/realtime.rs:31\xe2\x80\x93"
                            "54" CODE_OFF);
    free(got);
}

static void test_link_file_descriptive_label_keeps_shape(void)
{
    char *got = render_one("[the guide](docs/guide.md#L3)");
    EXPECT_STR_EQ(got,
                  DIM "[" OFF "the guide" DIM "](" OFF CODE "docs/guide.md:3" CODE_OFF DIM ")" OFF);
    free(got);
}

static void test_link_other_target_stays_plain(void)
{
    char *got = render_one("[top](#intro)");
    EXPECT_STR_EQ(got, DIM "[" OFF "top" DIM "](" OFF "#intro" DIM ")" OFF);
    free(got);
}

static void test_link_inline_restores_enclosing_bold(void)
{
    char *got = render_one("**see [x](https://y.z) ok**");
    EXPECT_STR_EQ(got, BLD "see " DIM "[" OFF BLD "x" DIM "](" OFF BLD URL("https://y.z") DIM
                  ")" OFF BLD " ok" OFF);
    free(got);
}

static void test_link_inline_keeps_enclosing_italic(void)
{
    char *got = render_one("_a [*b*](#c) d_");
    EXPECT_STR_EQ(got, ITAL "a " DIM "[" OFF ITAL "b" ITAL_OFF ITAL DIM "](" OFF "#c" DIM ")" OFF
                            " d" ITAL_OFF);
    free(got);
}

static void test_link_label_code_keeps_heading_style(void)
{
    char *got = render_one("# See [`c` d](#e)");
    EXPECT(got && strstr(got, CODE "c" CODE_OFF BLD " d") != NULL);
    free(got);
}

static void test_link_wrap_keeps_label_undimmed(void)
{
    char *got = render_width("see [the docs](#x)", 13);
    EXPECT_STR_EQ(got, "see " DIM "[" OFF "the docs" DIM CUB(5) ERASE "\n" OFF "docs" DIM "](" OFF
                                                                      "#x" DIM ")" OFF);
    free(got);
}

static void test_link_that_fits_a_row_wraps_whole(void)
{
    char *got = render_width("one two three [some label](#x) end", 20);
    EXPECT_STR_EQ(got, "one two three " DIM "[" OFF "some " CUB(7) ERASE
                  "\n" DIM "[" OFF "some label" DIM "](" OFF "#x" DIM ")" OFF " end");
    free(got);

    /* The label's width is its rendered text, without its markup, so these links move whole. */
    got = render_width("one two three [**some label**](#x)", 20);
    const char *row = got ? strrchr(got, '\n') : NULL;
    EXPECT(row && strstr(row, DIM "[") && strstr(row, "some label"));
    free(got);
    got = render_width("one two three [`ab \xe4\xb8\xad\xe6\x96\x87\xe4\xb8\xad\xe6\x96\x87`](#x)",
                       20);
    row = got ? strrchr(got, '\n') : NULL;
    EXPECT(row && strstr(row, DIM "[") && strstr(row, "ab "));
    free(got);
}

static void test_link_target_that_fits_a_row_starts_one(void)
{
    /* The whole link is too long for a row, but its target alone fits on one. */
    char *got = render_width("one [some label](#abcdefghijklmnopqrstuvw)", 30);
    EXPECT_STR_EQ(got, "one " DIM "[" OFF "some label" DIM "]\n(" OFF "#abcdefghijklmnopqrstuvw" DIM
                       ")" OFF);
    free(got);

    /* A label's first word is placed like any run: this one goes on from where it starts. */
    got = render_width("see [https://example.com/a/path/wider/than/the/row](#x)", 30);
    EXPECT_STR_EQ(got, "see " DIM "[" OFF URL("https://example.com/a/path/wider/than/the/row") DIM
                  "]\n(" OFF "#x" DIM ")" OFF);
    free(got);

    /* The label's last word stays, though it would fit on the target's row. */
    got = render_width("one two [some label words](#abcdefghijklmnopqrstu)", 30);
    EXPECT_STR_EQ(got, "one two " DIM "[" OFF "some label words" DIM "]\n(" OFF
                       "#abcdefghijklmnopqrstu" DIM ")" OFF);
    free(got);
}

/* Render unstyled at wrap_width for a terminal edge_cols wide and return what that terminal
 * shows. */
static char *render_on_terminal(const char *input, int wrap_width, int edge_cols)
{
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, wrap_width, 0);
    md_set_styled(m, 0);
    md_set_edge_cols(m, edge_cols);
    md_feed(m, input, strlen(input));
    md_flush(m);
    md_free(m);
    char *raw = buf_steal(&out);
    char *visible = interpret_terminal(raw ? raw : "", edge_cols);
    free(raw);
    return visible;
}

static void test_edge_cols_applies_to_later_output(void)
{
    char *got = render_on_terminal("aaaaaaaaaaaaaa bb cc dd", 10, 12);
    EXPECT_STR_EQ(got, "aaaaaaaaaaaa\naa bb cc\ndd");
    free(got);
}

static void test_link_on_wide_terminal(void)
{
    /* Only the target needs a new row, even when the terminal can show the whole line. */
    char *got = render_on_terminal("one two [some label words](https://example.org/path).", 30, 64);
    EXPECT_STR_EQ(got, "one two [some label words]\n(https://example.org/path).");
    free(got);

    /* A long label is prose, even if its target is short. */
    got = render_on_terminal("one [a label with several words](#x)", 20, 50);
    EXPECT_STR_EQ(got, "one [a label with\nseveral words](#x)");
    free(got);

    /* An overwide target can still use the extra columns when it starts well before the margin. */
    got = render_on_terminal("one [some label](https://example.org/a/long/path).", 30, 64);
    EXPECT_STR_EQ(got, "one [some label](https://example.org/a/long/path).");
    free(got);
}

static void test_link_in_reflowed_table(void)
{
    const char *table =
        "| Doc |\n|---|\n| See [Getting Started](https://example.org/a/long/path). |";
    char *got = render_on_terminal(table, 36, 80);
    EXPECT_STR_EQ(
        got, "\xe2\x80\xa2 Doc: See [Getting Started]\n  (https://example.org/a/long/path).\n");
    free(got);
}

static void test_link_with_trailing_punctuation(void)
{
    /* The link fits beside the field name, but its period would move the entire value. */
    const char *table = "| Doc | Other |\n|---|---|\n"
                        "| [A useful reference](https://example.org/tips). | Details |";
    char *got = render_on_terminal(table, 53, 80);
    EXPECT_STR_EQ(got, "\xe2\x80\xa2 Doc: [A useful reference]\n  (https://example.org/tips).\n"
                       "  Other: Details\n");
    free(got);

    /* The closing parenthesis alone would fill the terminal's last column. */
    const char *input = "See [Quick Start Tips](https://example.org/a/long/path).";
    got = render_on_terminal(input, 32, (int)strlen(input) - 1);
    EXPECT_STR_EQ(got, "See [Quick Start Tips]\n(https://example.org/a/long/path).");
    free(got);

    const char *link = "[Quick Start Tips](https://example.org/tips).";
    got = render_split(link, (int)strlen(link) - 1, strlen(link) - 1);
    EXPECT_STR_EQ(got, DIM "[" OFF "Quick Start Tips" DIM "]\n(" OFF URL("https://example.org/tips")
                           DIM ")" OFF ".");
    free(got);
}

static void test_word_replayed_past_edge_is_not_erased_again(void)
{
    char *got = render_on_terminal("100. https://example.com/abcdef abcdefghijklmnopqrstuvwxyzAB "
                                   "0123456789012345678901234567 end",
                                   29, 30);
    EXPECT_STR_EQ(got, "100. https://example.com/abcde\nf\n     abcdefghijklmnopqrstuvwxy\nzAB\n"
                       "     0123456789012345678901234\n567 end");
    free(got);
}

static void test_runs_too_long_for_any_row_flow_on(void)
{
    /* The label's last word stays with it, and the target goes on from where it starts. */
    char *got = render_width("one two [some label](#a-target-wider-than-any-row-at-all) end", 30);
    EXPECT_STR_EQ(got, "one two " DIM "[" OFF "some label" DIM "](" OFF
                       "#a-target-wider-than-any-row-at-all" DIM ")" OFF "\nend");
    free(got);

    got = render_width("see https://example.com/a/path/wider/than/the/row end", 30);
    EXPECT_STR_EQ(got, "see " URL("https://example.com/a/path/wider/than/the/row") "\nend");
    free(got);

    /* A code span's first word is its run, and it waits to arrive whole. */
    const char *code = "see `src/some/deeply/nested/module/file.c` end";
    const char *want = "see " CODE "src/some/deeply/nested/module/file.c" CODE_OFF "\nend";
    got = render_width(code, 30);
    EXPECT_STR_EQ(got, want);
    free(got);
    got = render_bytewise(code, 30);
    EXPECT_STR_EQ(got, want);
    free(got);
}

static void test_long_code_word_renders_alike_across_feeds(void)
{
    /* A code word longer than the lookahead opens its span without waiting for its end. */
    struct buf in;
    buf_init(&in);
    buf_append_str(&in, "see `");
    for (int k = 0; k < 9000; k++)
        buf_append_str(&in, "x");
    buf_append_str(&in, "` end");
    char *whole = render_width(in.data, 30);
    char *split = render_split(in.data, 30, in.len - 5);
    EXPECT(whole && strstr(whole, CODE "xxxx") && strstr(whole, CODE_OFF "\nend"));
    EXPECT_STR_EQ(split, whole);
    free(whole);
    free(split);
    buf_free(&in);
}

static void test_link_after_em_dash_wraps_dimmed(void)
{
    /* The dash's owed space is the break, so the dim opener must follow it onto the next row. */
    char *got = render_width("12345678901234567\xe2\x80\x94[guide](#top)", 20);
    EXPECT_STR_EQ(got, "12345678901234567 " EMD " " DIM CUB(1) ERASE
                  "\n" OFF DIM "[" OFF "guide" DIM "](" OFF "#top" DIM ")" OFF);
    free(got);
}

static void test_link_autolink_drops_brackets(void)
{
    char *got = render_one("<https://y.org> a < b <b> <https://x y>");
    EXPECT_STR_EQ(got, URL("https://y.org") " a < b <b> <" URL("https://x") " y>");
    free(got);
}

static void test_link_non_ascii_url_has_no_hyperlink(void)
{
    char *got = render_one("<https://\xc3\xa9.fr>");
    EXPECT_STR_EQ(got, LNK "https://\xc3\xa9.fr" LNK_OFF);
    free(got);
}

static void test_link_inline_feed_split_invariant(void)
{
    const char *in = "see [the docs](https://x.com/a) and <https://y.org> now";
    char *whole = render_one(in);
    char *bytewise = render_bytewise(in, 0);
    EXPECT_STR_EQ(bytewise, whole);
    free(whole);
    free(bytewise);
}

static void test_link_after_em_dash(void)
{
    char *got = render_one("docs\xe2\x80\x94https://x.com");
    EXPECT_STR_EQ(got, "docs " EMD " " URL("https://x.com"));
    free(got);
}

static void test_link_in_heading(void)
{
    char *got = render_one("# See https://x.com\nrest");
    EXPECT_STR_EQ(got, BLD "See " URL("https://x.com") OFF "\n\nrest");
    free(got);
}

static void test_link_in_table_cell(void)
{
    char *got = render_one("| a | b |\n|---|---|\n| https://x.com | y |\n");
    EXPECT(got && strstr(got, URL("https://x.com")) != NULL);
    free(got);

    /* Dimmed syntax restores the header's bold. */
    got = render_one("| [x](https://y.z) |\n|---|\n| a |\n");
    EXPECT(got && strstr(got, DIM "[" OFF BLD "x" DIM "](" OFF BLD) != NULL);
    free(got);
    /* A reflowed cell ends the link with its URL, so no later wrap reopens the underline. */
    for (int width = 20; width <= 40; width++) {
        got = render_width("| a | b |\n|---|---|\n| see https://x.com then more words here | y |\n",
                           width);
        const char *url = got ? strstr(got, URL("https://x.com")) : NULL;
        EXPECT(url && strstr(url + strlen(URL("https://x.com")), LNK) == NULL);
        free(got);
    }

    /* An edge wrap before the URL resolves before the link opens, keeping the indent out of it. */
    got = render_width("| a | b |\n|---|---|\n| 123456789012345 https://x.com | y |\n", 20);
    EXPECT(got && strstr(got, "\n  " URL("https://x.com")) != NULL);
    free(got);
}

static void test_link_feed_split_invariant(void)
{
    const char *in = "go https://example.com/x yes";
    const char *want = "go " URL("https://example.com/x") " yes";
    char *split = render_split(in, 0, 6);
    EXPECT_STR_EQ(split, want);
    free(split);
    char *bytewise = render_bytewise(in, 0);
    EXPECT_STR_EQ(bytewise, want);
    free(bytewise);
}

static void test_link_wrap_break_reopens_link(void)
{
    /* The retro-wrap must close the eagerly opened underline and hyperlink before the fresh row and
     * replay the openers with the word. */
    char *got = render_width("some words https://example.com", 20);
    EXPECT_STR_EQ(got, "some words " LNK ANSI_HYPERLINK_OPEN
                       "https://example.com" ANSI_STRING_TERMINATOR "https://e" CUB(10) ERASE
                  "\n" LNK_OFF ANSI_HYPERLINK_END URL("https://example.com"));
    free(got);
}

static void test_link_opens_after_pending_wrap(void)
{
    /* The underline and hyperlink must not cover the newline and hanging indent. */
    char *got = render_width("- word https://x.com", 6);
    EXPECT_STR_EQ(got, BUL "word\n  " URL("https://x.com"));
    free(got);
}

static void test_link_unstyled_mode_no_escapes(void)
{
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 0, 0);
    md_set_styled(m, 0);
    const char *in = "see https://example.com. [a](https://x.com) <https://y.org>";
    md_feed(m, in, strlen(in));
    md_flush(m);
    md_free(m);
    char *got = buf_steal(&out);
    EXPECT_STR_EQ(got, "see https://example.com. [a](https://x.com) https://y.org");
    free(got);
}

/* ---------- thematic break ---------- */

static void test_divider_is_a_short_dim_rule(void)
{
    char *got = render_wrap("a\n\n---\n\nb", 40);
    EXPECT_STR_EQ(got, "a\n\n" HRULE "\n\nb");
    free(got);
}

static void test_divider_shrinks_on_narrow_width(void)
{
    char *got = render_wrap("a\n\n***\n\nb", 5);
    EXPECT_STR_EQ(got, "a\n\n" DIM "-----" OFF "\n\nb");
    free(got);
}

static void test_wrap_no_autowrap_when_sgr_after_edge_space(void)
{
    /* A style marker right after an edge-space neither autowraps nor commits the pending wrap: the
     * edge-space is dropped and the next visible byte starts the new row. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 7, 0);
    md_feed(m, "foo bar **baz**", 15);
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    EXPECT_STR_EQ(s, "foo bar" BLD "\nbaz" OFF);
    free(s);
}

static void test_wrap_sgr_during_pending_wrap_no_extra_blank_line(void)
{
    /* A style closer between a pending edge-space and a paragraph break does not commit the wrap,
     * so one blank line separates the paragraphs, not two. */
    char *got = render_wrap("`foo bar `\n\nnext", 7);
    EXPECT_STR_EQ(got, CODE "foo bar" CODE_OFF "\n\nnext");
    free(got);
}

static void test_wrap_sgr_during_pending_wrap_at_eof(void)
{
    /* At EOF, a closer after a dropped edge-space leaves the pending wrap unresolved: one styled
     * run. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 7, 0);
    md_feed(m, "`foo bar `", 10);
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    EXPECT_STR_EQ(s, CODE "foo bar" CODE_OFF);
    free(s);
}

static void test_wrap_replay_restores_sgr_state_at_break(void)
{
    /* Retro-wrap restores the style at the break before replaying, so a partial word keeps the
     * style it had there: in "**foo bar**baz" at width 8, the replayed "bar" stays bold although
     * its closer was already sent. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 8, 0);
    md_feed(m, "**foo bar**baz", 14);
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    EXPECT_STR_EQ(s, BLD "foo bar" OFF "b" CUB(5) ERASE "\n" BLD "bar" OFF "baz");
    free(s);
}

static void test_wrap_eof_preserves_trailing_space_when_within_budget(void)
{
    /* A trailing space within the budget is kept at EOF, as inside a code span. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 80, 0);
    md_feed(m, "`x `", 4);
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    EXPECT_STR_EQ(s, CODE "x " CODE_OFF);
    free(s);
}

static void test_wrap_hard_newline_drops_trailing_edge_space(void)
{
    /* A space past the edge is dropped at a hard newline; emitting it would autowrap and leave
     * a blank row. */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 7, 0);
    md_feed(m, "foo bar \n\nnext", 14);
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    EXPECT_STR_EQ(s, "foo bar\n\nnext");
    free(s);
}

static void test_wrap_sgr_after_break_space_preserves_source_order(void)
{
    /* Without a wrap, spaces and escapes go out in source order. */
    char *got = render_wrap("foo `bar` baz", 80);
    EXPECT_STR_EQ(got, "foo " CODE "bar" CODE_OFF " baz");
    free(got);
}

static void test_wrap_no_escapes_when_break_at_budget_edge(void)
{
    /* A space that would land past the budget is dropped and only its newline deferred, so
     * wrapping there needs no cursor-back: the stream is just "foo bar\nbaz". */
    struct buf out;
    buf_init(&out);
    struct md_renderer *m = md_new(capture, &out, 7, 0);
    md_feed(m, "foo bar baz", 11);
    md_flush(m);
    md_free(m);
    char *s = buf_steal(&out);
    EXPECT_STR_EQ(s, "foo bar\nbaz");
    free(s);
}

static void test_wrap_hard_break_at_budget_no_extra_line(void)
{
    /* Hard-break spaces landing on the budget give one break, not a row holding a stray space. */
    char *got = render_wrap("aaaaa  \nbar", 5);
    EXPECT_STR_EQ(got, "aaaaa\nbar");
    free(got);
}

static void test_wrap_heading(void)
{
    char *got = render_wrap("## A very long heading that exceeds the budget\n", 20);
    EXPECT_STR_EQ(got, BLD "A very long heading\nthat exceeds the\nbudget" OFF "\n");
    free(got);

    /* A numbered heading takes no list-item hanging indent. */
    got = render_wrap("## 10. Common misconfigurations\n", 20);
    EXPECT_STR_EQ(got, BLD "10. Common\nmisconfigurations" OFF "\n");
    free(got);
}

/* ---------- md_cols: the width every renderer is built with ---------- */

/* Retro-wrap's cursor math assumes the cursor sits past the last glyph, which deferred autowrap
 * breaks in the last column, so md_cols stays below the real edge at any display width. */
static void test_md_cols_never_reaches_last_column(void)
{
    int edge = term_width();
    setenv("HAX_DISPLAY_WIDTH", "500", 1);
    EXPECT(display_width() == 500); /* configuration alone would overflow */
    EXPECT(md_cols() == edge - 1);
    setenv("HAX_DISPLAY_WIDTH", "terminal", 1);
    EXPECT(md_cols() == edge - 1);
    unsetenv("HAX_DISPLAY_WIDTH");
}

/* A display width comfortably inside the terminal is used as-is — the edge reservation only bites
 * when the two would collide. */
static void test_md_cols_follows_narrower_display_width(void)
{
    int edge = term_width();
    if (edge < 40) {
        T_SKIP("terminal too narrow to distinguish the cases");
        return;
    }
    setenv("HAX_DISPLAY_WIDTH", "30", 1);
    EXPECT(md_cols() == 30);
    unsetenv("HAX_DISPLAY_WIDTH");
}

int main(void)
{
    /* Wrapped tests measure cells with utf8_codepoint_cells, which needs a UTF-8 LC_CTYPE. */
    locale_init_utf8();

    test_plain_ascii();
    test_utf8_passthrough();
    test_empty();
    test_single_blank_line_preserved();
    test_multiple_blank_lines_collapse();
    test_leading_blank_lines_stripped();
    test_blank_lines_preserved_in_code_fence();
    test_collapse_blank_lines_split_across_feeds();

    test_bold_simple();
    test_bold_in_sentence();

    test_italic_star();
    test_italic_underscore();

    test_inline_code();
    test_bold_around_code();

    test_heading_h3();
    test_heading_then_paragraph();
    test_heading_end_closes_emphasis();
    test_hash_no_space_is_text();
    test_heading_h4_to_h6();
    test_split_heading_h4();
    test_heading_blank_separation();
    test_heading_blank_above();

    test_code_fence();
    test_code_fence_tab_expanded_to_four_spaces();
    test_code_fence_with_lang();
    test_code_fence_lang_with_attrs();
    test_code_fence_lang_split_across_feeds();
    test_code_fence_inner_markers_verbatim();
    test_code_fence_inner_with_info_is_content();
    test_code_fence_four_backticks_wraps_three();
    test_code_fence_three_backticks_dont_close_four();
    test_code_fence_closer_with_trailing_spaces();
    test_code_fence_crlf_closer();
    test_code_fence_crlf_lang();

    test_star_space_is_list_marker();
    test_dash_list_passthrough();
    test_numbered_list_passthrough();
    test_list_with_bold();
    test_bullet_collapses_padded_marker();
    test_numbered_collapses_padded_marker();
    test_padded_marker_indent_preserved();
    test_padded_marker_split_across_feeds();
    test_numbered_marker_only_at_eof();
    test_bullet_marker_only_at_eof_stays_literal();
    test_bare_marker_no_space_stays_literal();

    test_em_dash_tight_gets_spaced();
    test_em_dash_spaced_stays_spaced();
    test_em_dash_spaces_only_the_crowded_side();
    test_em_dash_neighbors_are_rendered_glyphs();
    test_em_dash_next_to_literal_marker();
    test_em_dash_before_emphasis_closer();
    test_em_dash_spacing_is_symmetric_around_digits();
    test_em_dash_at_stream_edges();
    test_em_dash_before_line_break_uses_soft_join();
    test_em_dash_in_code_stays_tight();
    test_non_em_dash_glyph_stays_eager();
    test_em_dash_split_across_feeds();

    test_split_double_star();
    test_split_inline_code();
    test_split_fence_at_line_start();
    test_split_heading();

    test_feed_partition_invariance();
    test_feed_emits_prose_eagerly();
    test_feed_emits_definite_block_break_eagerly();
    test_short_fence_candidate_reaches_inline_dispatch();
    test_indented_fence_prefix_normalizes_before_defer();

    test_flush_emits_unterminated_marker();
    test_flush_emits_pending_tail();
    test_flush_closes_italic_at_eof();
    test_flush_closes_underscore_italic_at_eof();
    test_flush_closes_bold_at_eof();
    test_flush_closes_fence_at_eof();

    test_reset_clears_state();

    test_emit_kind_separates_content_and_sgr();
    test_emit_kind_marks_wrap_cursor_control_raw();
    test_emit_kind_covers_table_paths();

    test_styled_mode_transition_soft_resets();
    test_in_table_tracks_buffering();

    test_inline_code_bold_marker_verbatim();
    test_inline_code_underscore_verbatim();
    test_code_fence_all_markers_verbatim();

    test_intraword_underscore_literal();
    test_intraword_star_literal();
    test_intraword_double_star_literal();
    test_underscore_at_word_boundary_opens();
    test_intraword_underscore_split_across_feeds();
    test_underscore_after_space_split_across_feeds();

    test_spaced_star_arithmetic();
    test_spaced_double_star();
    test_indented_list_marker_literal();
    test_underscore_with_space_right();
    test_backslash_escapes_punctuation();
    test_backslash_escapes_line_start_markers();
    test_backslash_before_newline_is_hard_break();
    test_backslash_after_url_is_hard_break();
    test_backslash_escape_split_across_feeds();
    test_backslash_is_literal_in_code();
    test_escaped_pipe_renders_in_table_cell();
    test_underscore_does_not_close_star_italic();
    test_underscore_span_keeps_inner_identifiers();
    test_double_underscore_is_bold();
    test_bold_closes_only_with_its_delimiter();
    test_whole_input_leaves_unclosed_openers_literal();
    test_whole_input_opens_spans_closed_in_the_paragraph();
    test_whole_input_closer_must_precede_the_next_block();
    test_whole_input_closes_only_after_text();
    test_whole_input_pairs_runs_as_emphasis_reads_them();
    test_table_cells_open_only_closed_spans();

    test_fence_long_info_split_across_feeds();

    test_soft_join_after_closing_bold();
    test_eof_thematic_no_trailing_newline();
    test_eof_setext_h1_no_trailing_newline();
    test_eof_setext_h2_no_trailing_newline();
    test_eof_thematic_spaced_no_trailing_newline();
    test_eof_bare_thematic_no_trailing_newline();
    test_crlf_thematic_break();
    test_eof_soft_join_digits();
    test_eof_soft_join_dash_alone();
    test_eof_soft_join_hash_alone();
    test_eof_hard_break_trailing_spaces_ambiguous_prefix();
    test_hard_break_crlf();
    test_eof_hard_break_blank();
    test_soft_break_simple_join();
    test_soft_break_skip_leading_whitespace();
    test_soft_break_no_double_space();
    test_hard_break_trailing_two_spaces();
    test_hard_break_trailing_two_spaces_after_code_span();
    test_hard_break_trailing_spaces_split_across_feeds();
    test_hard_break_separates_unstyled_bold_phrases();
    test_soft_break_single_trailing_space();
    test_hard_break_carries_emphasis();
    test_trailing_spaces_before_delimiter_soft_join();
    test_hard_break_before_block_closes_emphasis();
    test_hard_break_before_fence_closes_emphasis();
    test_hard_break_blank_line();
    test_hard_break_blank_line_4_spaces();
    test_hard_break_blank_line_with_tab();
    test_soft_join_hash_no_space();
    test_line_start_hash_no_space();
    test_hard_break_list_marker();
    test_hard_break_dash_list();
    test_hard_break_numbered_list();
    test_hard_break_heading();
    test_hard_break_fence();
    test_soft_break_carries_bold();
    test_soft_break_across_feeds();
    test_soft_break_paragraph_break_across_feeds();
    test_code_fence_no_soft_join();
    test_hard_break_table_row();
    test_hard_break_indented_bullet_preserves_indent();
    test_hard_break_indented_bullet_no_parent();
    test_hard_break_indented_heading();
    test_hard_break_indented_fence();
    test_code_fence_indented_closer_closes();
    test_code_fence_indented_closer_at_eof();
    test_soft_join_4_leading_spaces_not_marker();
    test_line_start_indented_heading();
    test_line_start_indented_fence();
    test_line_start_indented_thematic();
    test_line_start_indented_after_blank();
    test_line_start_indented_bullet_preserves();
    test_hard_break_blockquote();
    test_blockquote_markers_dim_in_source_form();
    test_hard_break_blockquote_preserves_continuation_indent();
    test_hard_break_table_preserves_continuation_indent();
    test_hard_break_thematic_dashes();
    test_hard_break_thematic_stars();
    test_hard_break_thematic_underscores();
    test_hard_break_setext_h1_underline();
    test_hard_break_spaced_thematic_underscores();
    test_hard_break_spaced_thematic_stars();
    test_soft_join_double_dash_is_not_thematic();
    test_hard_break_plus_bullet();
    test_hard_break_numbered_paren();

    test_real_world_paragraph();

    test_wrap_disabled_byte_exact();
    test_wrap_long_paragraph();
    test_wrap_multiple_breaks();
    test_wrap_under_budget_unchanged();
    test_wrap_long_word_overflow();
    test_wrap_phantom_reserves_last_column();
    test_wrap_phantom_list_reserves_last_column();
    test_wrap_phantom_last_column_drops_char();
    test_wrap_list_indent();
    test_wrap_numbered_list_indent();
    test_wrap_long_numbered_marker_indent();
    test_wrap_nested_bullet_hanging_indent();
    test_wrap_dash_list_indent();
    test_wrap_soft_join_then_wrap();
    test_wrap_preserves_hard_break();
    test_wrap_skips_code_fence();
    test_wrap_carries_bold_across_break();
    test_wrap_inline_code_breaks_at_space();
    test_wrap_multibyte_codepoints();
    test_wrap_soft_wrapped_list_item();
    test_soft_join_indented_continuation();
    test_wrap_indented_continuation_reflows();
    test_wrap_blank_line_continuation_indents();
    test_wrap_code_fence_in_list_item();

    test_table_buffering_is_feed_split_invariant();
    test_table_cell_inline_styles();
    test_em_dash_in_table_cell_keeps_alignment();
    test_table_cell_block_markers_stay_literal();
    test_table_header_cell_inline_bold_stays_bold();
    test_table_header_only_eof_no_newline();
    test_table_rejected_eof_row_stays_literal();
    test_table_long_streamed_row_no_leak();
    test_table_oversized_inprogress_row_bails();
    test_table_oversized_complete_row_passes_through();
    test_table_oversized_header_passes_through();
    test_table_eof_over_cap_row_passes_through();
    test_table_reflow_value_keeps_bold_across_wrap();

    test_link_bare_url_styled();
    test_link_http_scheme();
    test_link_ends_at_eof();
    test_link_trailing_punctuation_stays_prose();
    test_link_balanced_paren_kept_wrapping_paren_trimmed();
    test_link_scheme_case_insensitive();
    test_link_balanced_brackets_kept_wrapping_brackets_trimmed();
    test_link_balanced_braces_kept_wrapping_braces_trimmed();
    test_link_stops_at_backtick();
    test_link_underscores_are_not_emphasis();
    test_link_inside_bold();
    test_link_scheme_only_stays_prose();
    test_link_inline_dims_syntax();
    test_link_inline_label_keeps_styles();
    test_link_brackets_without_target_stay_literal();
    test_link_file_label_naming_it_shows_reference();
    test_link_file_descriptive_label_keeps_shape();
    test_link_other_target_stays_plain();
    test_link_inline_restores_enclosing_bold();
    test_link_inline_keeps_enclosing_italic();
    test_link_label_code_keeps_heading_style();
    test_link_wrap_keeps_label_undimmed();
    test_link_that_fits_a_row_wraps_whole();
    test_runs_too_long_for_any_row_flow_on();
    test_long_code_word_renders_alike_across_feeds();
    test_link_target_that_fits_a_row_starts_one();
    test_edge_cols_applies_to_later_output();
    test_link_on_wide_terminal();
    test_link_in_reflowed_table();
    test_link_with_trailing_punctuation();
    test_word_replayed_past_edge_is_not_erased_again();
    test_link_after_em_dash_wraps_dimmed();
    test_link_autolink_drops_brackets();
    test_link_non_ascii_url_has_no_hyperlink();
    test_link_inline_feed_split_invariant();
    test_link_after_em_dash();
    test_link_in_heading();
    test_link_in_table_cell();
    test_link_feed_split_invariant();
    test_link_wrap_break_reopens_link();
    test_link_opens_after_pending_wrap();
    test_link_unstyled_mode_no_escapes();

    test_divider_is_a_short_dim_rule();
    test_divider_shrinks_on_narrow_width();

    test_wrap_no_escapes_when_break_at_budget_edge();
    test_wrap_no_autowrap_when_sgr_after_edge_space();
    test_wrap_sgr_during_pending_wrap_no_extra_blank_line();
    test_wrap_sgr_during_pending_wrap_at_eof();
    test_wrap_sgr_after_break_space_preserves_source_order();
    test_wrap_replay_restores_sgr_state_at_break();
    test_wrap_hard_newline_drops_trailing_edge_space();
    test_wrap_eof_preserves_trailing_space_when_within_budget();
    test_wrap_hard_break_at_budget_no_extra_line();
    test_wrap_heading();
    test_md_cols_never_reaches_last_column();
    test_md_cols_follows_narrower_display_width();

    T_REPORT();
}
