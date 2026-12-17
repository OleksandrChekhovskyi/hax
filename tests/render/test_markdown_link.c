/* SPDX-License-Identifier: MIT */
#include <stdlib.h>
#include <string.h>

#include "buf.h"
#include "harness.h"
#include "render/markdown_link.h"

static int scan_inline(const char *s, int final, struct md_inline_link *link)
{
    return md_link_scan_inline(s, strlen(s), final, link);
}

static void test_scan_inline_offsets(void)
{
    struct md_inline_link link;
    EXPECT(scan_inline("[a](b) c", 0, &link) == 1);
    EXPECT(link.label_end == 2 && link.target_start == 4 && link.target_end == 5);

    /* Balanced parentheses stay in the target. */
    EXPECT(scan_inline("[a](x_(y)) c", 0, &link) == 1);
    EXPECT(link.target_end == 9);

    /* A code span or escape may hold a bracket. */
    EXPECT(scan_inline("[`a]` \\] b](c)", 0, &link) == 1);
    EXPECT(link.label_end == 10);
}

static void test_scan_inline_rejects(void)
{
    struct md_inline_link link;
    EXPECT(scan_inline("[a] b", 0, &link) == 0);
    EXPECT(scan_inline("[a [b](c)", 0, &link) == 0);
    EXPECT(scan_inline("[a\nb](c)", 0, &link) == 0);
    EXPECT(scan_inline("[a](b c)", 0, &link) == 0);
    EXPECT(scan_inline("[a]() ", 0, &link) == 0);
    EXPECT(scan_inline("[`a\n](b)", 0, &link) == 0);
}

static void test_scan_inline_waits_for_more(void)
{
    struct md_inline_link link;
    EXPECT(scan_inline("[a", 0, &link) == -1);
    EXPECT(scan_inline("[a]", 0, &link) == -1);
    EXPECT(scan_inline("[a](b", 0, &link) == -1);
    EXPECT(scan_inline("[a](b", 1, &link) == 0);
    EXPECT(scan_inline("[a]", 1, &link) == 0);
}

static void test_scan_autolink(void)
{
    size_t end = 0;
    EXPECT(md_link_scan_autolink("<https://x> y", 13, 0, &end) == 1 && end == 10);
    EXPECT(md_link_scan_autolink("<https://x y>", 13, 0, &end) == 0);
    EXPECT(md_link_scan_autolink("<https://>", 10, 0, &end) == 0);
    EXPECT(md_link_scan_autolink("<b>", 3, 0, &end) == 0);
    EXPECT(md_link_scan_autolink("<htt", 4, 0, &end) == -1);
    EXPECT(md_link_scan_autolink("<https://x", 10, 1, &end) == 0);
}

static enum md_link_kind kind(const char *target)
{
    return md_link_kind(target, strlen(target));
}

static void test_link_kind(void)
{
    EXPECT(kind("https://x.org") == MD_LINK_WEB);
    EXPECT(kind("HTTP://x.org") == MD_LINK_WEB);
    EXPECT(kind("#intro") == MD_LINK_OTHER);
    EXPECT(kind("mailto:a@b.org") == MD_LINK_OTHER);
    EXPECT(kind("vscode-insiders://file/a.c#L5") == MD_LINK_OTHER);
    EXPECT(kind("src/x.c") == MD_LINK_FILE);
    EXPECT(kind("../a.md") == MD_LINK_FILE);
    EXPECT(kind("/abs/x.c") == MD_LINK_FILE);
    EXPECT(kind("Makefile:11") == MD_LINK_FILE);
    EXPECT(kind("kitty/window.py:1682") == MD_LINK_FILE);
    EXPECT(kind("main.c:5") == MD_LINK_FILE);
}

static void expect_reference(const char *target, const char *label, const char *want,
                             int want_names_file)
{
    struct buf out;
    buf_init(&out);
    int names_file = md_link_file_reference(target, strlen(target), label, strlen(label), &out);
    char *got = buf_steal(&out);
    EXPECT_STR_EQ(got ? got : "", want);
    EXPECT(names_file == want_names_file);
    free(got);
}

static void test_file_reference_label_names_file(void)
{
    expect_reference("./docs/configuration.md", "docs/configuration.md", "docs/configuration.md",
                     1);
    expect_reference("src/x.h#L115", "`src/x.h:115`", "src/x.h:115", 1);
    expect_reference("kitty/window.py:1682", "kitty/window.py:1682", "kitty/window.py:1682", 1);
    expect_reference("../hax-mcp/Makefile#L11", "hax-mcp/Makefile:11", "../hax-mcp/Makefile:11", 1);
    expect_reference("src/parser.c#L31", "parser.c:31-54", "src/parser.c:31-54", 1);
    /* The label's line fills a target without one; models write ranges with an en dash. */
    expect_reference("codex-rs/tui/realtime.rs",
                     "realtime.rs:31\xe2\x80\x93"
                     "54",
                     "codex-rs/tui/realtime.rs:31\xe2\x80\x93"
                     "54",
                     1);
}

static void test_file_reference_descriptive_label(void)
{
    expect_reference("guide.md", "pricing comparison", "guide.md", 0);
    expect_reference("src/x.c#L5-L9", "the parser", "src/x.c:5-9", 0);
    expect_reference("docs/configuration.md#providers", "Providers",
                     "docs/configuration.md#providers", 0);
    /* Only whole path components name the file. */
    expect_reference("lib/foo.rs", "o.rs", "lib/foo.rs", 0);
    expect_reference("./", "project root", "./", 0);
}

int main(void)
{
    test_scan_inline_offsets();
    test_scan_inline_rejects();
    test_scan_inline_waits_for_more();
    test_scan_autolink();
    test_link_kind();
    test_file_reference_label_names_file();
    test_file_reference_descriptive_label();

    T_REPORT();
}
