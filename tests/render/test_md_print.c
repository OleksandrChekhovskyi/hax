/* SPDX-License-Identifier: MIT */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "harness.h"
#include "render/md_print.h"
#include "system/locale.h"

static char *print_to_string(const char *text, size_t len, int width)
{
    char *out = NULL;
    size_t out_len = 0;
    FILE *stream = open_memstream(&out, &out_len);
    if (!stream) {
        perror("open_memstream");
        exit(1);
    }
    md_print(stream, text, len, width, 0);
    fclose(stream);
    return out;
}

/* The text a terminal shows: SGR runs are dropped, and any other escape is kept so a test sees
 * cursor movement that should have been resolved. */
static char *visible_text(const char *out)
{
    char *text = malloc(strlen(out) + 1);
    char *next = text;
    for (const char *p = out; *p;) {
        if (p[0] == '\x1b' && p[1] == '[') {
            size_t n = strspn(p + 2, "0123456789;");
            if (p[2 + n] == 'm') {
                p += 3 + n;
                continue;
            }
        }
        *next++ = *p++;
    }
    *next = '\0';
    return text;
}

static void test_wraps_into_settled_rows(void)
{
    const char *in = "Some **bold** words that wrap here";
    char *out = print_to_string(in, strlen(in), 12);
    char *text = visible_text(out);
    EXPECT_STR_EQ(text, "Some bold\nwords that\nwrap here\n");
    free(text);
    free(out);
}

static void test_drops_escapes_and_replaces_invalid_utf8(void)
{
    /* Fits the width only once the escapes are gone, so a kept one would force a wrap. */
    const char in[] = "1234567890 \x1b[31m12345\x1b[0m\a 1234 \xff";
    char *out = print_to_string(in, sizeof(in) - 1, 24);
    char *text = visible_text(out);
    EXPECT_STR_EQ(text, "1234567890 12345 1234 \xEF\xBF\xBD\n");
    free(text);
    free(out);
}

static void test_drops_surrounding_blank_lines(void)
{
    const char *in = "\n\n```\ncode\n```\n\n\n";
    char *out = print_to_string(in, strlen(in), 40);
    char *text = visible_text(out);
    EXPECT_STR_EQ(text, "code\n");
    free(text);
    free(out);
}

/* Trimming the blank lines after the last one must leave its bytes, which decide how it parses. */
static void test_final_line_parses_as_written(void)
{
    const char *heading = "| a | b |\n|---|---|\n| 1 | 2 |\n## Next\n\n";
    char *out = print_to_string(heading, strlen(heading), 40);
    char *text = visible_text(out);
    EXPECT(strstr(text, "\nNext\n") != NULL);
    EXPECT(strstr(text, "##") == NULL);
    free(text);
    free(out);

    const char *empty_item = "Items:\n\n- \n\n";
    out = print_to_string(empty_item, strlen(empty_item), 40);
    text = visible_text(out);
    EXPECT(strstr(text, "\xE2\x80\xA2") != NULL); /* the bullet glyph */
    EXPECT(strchr(text, '-') == NULL);
    free(text);
    free(out);
}

static void test_unclosed_emphasis_stays_literal(void)
{
    char *out = print_to_string("run(args, *, stdin)\n", 20, 0);
    EXPECT_STR_EQ(out, "run(args, *, stdin)\n");
    free(out);
}

static void test_empty_document_prints_nothing(void)
{
    char *out = print_to_string("", 0, 40);
    EXPECT_STR_EQ(out, "");
    free(out);
}

int main(void)
{
    /* Wrapping measures cells, which needs a UTF-8 LC_CTYPE. */
    locale_init_utf8();
    test_wraps_into_settled_rows();
    test_drops_escapes_and_replaces_invalid_utf8();
    test_drops_surrounding_blank_lines();
    test_final_line_parses_as_written();
    test_unclosed_emphasis_stays_literal();
    test_empty_document_prints_nothing();
    T_REPORT();
}
