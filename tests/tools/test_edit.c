/* SPDX-License-Identifier: MIT */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "harness.h"
#include "tool.h"
#include "xalloc.h"
#include "system/fs.h"

static char *seed_file(const char *dir, const char *name, const char *content)
{
    char *path = xasprintf("%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    EXPECT(f != NULL);
    fputs(content, f);
    fclose(f);
    return path;
}

static char *read_file(const char *path)
{
    size_t n = 0;
    return fs_read_file(path, &n);
}

static char *run_edits(const char *path, const char *edits)
{
    char *args = xasprintf("{\"path\":\"%s\",\"edits\":%s}", path, edits);
    char *out = TOOL_EDIT.run(args, NULL);
    free(args);
    return out;
}

static void test_edit_missing_path(void)
{
    char *out = TOOL_EDIT.run("{\"edits\":[{\"old_string\":\"a\",\"new_string\":\"b\"}]}", NULL);
    EXPECT(strstr(out, "missing 'path'") != NULL);
    free(out);
}

static void test_edit_missing_edits(void)
{
    char *out = TOOL_EDIT.run("{\"path\":\"/tmp/x\"}", NULL);
    EXPECT_STR_EQ(out, "missing 'old_string' and 'new_string', or 'edits'");
    free(out);
}

static void test_edit_takes_one_shape(void)
{
    char *out = TOOL_EDIT.run("{\"path\":\"/tmp/x\",\"old_string\":\"a\",\"new_string\":\"b\","
                              "\"edits\":[{\"old_string\":\"c\",\"new_string\":\"d\"}]}",
                              NULL);
    EXPECT_STR_EQ(out, "pass either 'old_string' and 'new_string' or 'edits', not both");
    free(out);

    out = TOOL_EDIT.run("{\"path\":\"/tmp/x\",\"replace_all\":true,"
                        "\"edits\":[{\"old_string\":\"c\",\"new_string\":\"d\"}]}",
                        NULL);
    EXPECT_STR_EQ(out, "put 'replace_all' inside each of 'edits' that needs it");
    free(out);
}

static void test_edit_empty_edits(void)
{
    char *out = run_edits("/tmp/x", "[]");
    EXPECT(strstr(out, "at least one edit") != NULL);
    free(out);
}

static void test_edit_edits_must_be_an_array(void)
{
    char *out = run_edits("/tmp/x", "\"[{\\\"old_string\\\">a\"");
    EXPECT_STR_EQ(out, "'edits' must be an array of {\"old_string\": ..., \"new_string\": ...} "
                       "objects, not a string");
    free(out);
}

static void test_edit_single_edit_beside_path(void)
{
    char *dir = t_tempdir();
    char *path = seed_file(dir, "f.txt", "foo\nfoo\n");

    char *args = xasprintf(
        "{\"path\":\"%s\",\"old_string\":\"foo\",\"new_string\":\"bar\",\"replace_all\":true}",
        path);
    char *out = TOOL_EDIT.run(args, NULL);
    EXPECT(strstr(out, "+bar") != NULL);
    free(out);
    free(args);

    args = xasprintf("{\"path\":\"%s\",\"new_string\":\"baz\"}", path);
    out = TOOL_EDIT.run(args, NULL);
    EXPECT_STR_EQ(out, "missing 'old_string'");
    free(out);
    free(args);

    char *got = read_file(path);
    EXPECT_STR_EQ(got, "bar\nbar\n");
    free(got);
    free(path);
}

static void test_edit_invalid_items(void)
{
    char *dir = t_tempdir();
    char *path = seed_file(dir, "f.txt", "a\n");
    static const struct {
        const char *edits;
        const char *error;
    } cases[] = {
        {"[\"a\"]", "edits[0]: must be an object like {\"old_string\": ..., \"new_string\": ...}, "
                    "not a string"},
        {"[{\"new_string\":\"b\"}]", "edits[0]: missing 'old_string'"},
        {"[{\"old_string\":\"a\"}]", "edits[0]: missing 'new_string'"},
        {"[{\"old_string\":\"\",\"new_string\":\"b\"}]",
         "edits[0]: 'old_string' must be non-empty"},
        {"[{\"old_string\":\"a\",\"new_string\":\"b\",\"replace_all\":\"true\"}]",
         "edits[0]: 'replace_all' must be true or false"},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char *out = run_edits(path, cases[i].edits);
        EXPECT(strstr(out, cases[i].error) != NULL);
        free(out);
    }

    char *got = read_file(path);
    EXPECT_STR_EQ(got, "a\n");
    free(got);
    free(path);
}

static void test_edit_unique_match(void)
{
    char *dir = t_tempdir();
    char *path = seed_file(dir, "f.txt", "alpha\nbeta\ngamma\n");

    char *out = run_edits(path, "[{\"old_string\":\"beta\",\"new_string\":\"BETA\"}]");
    EXPECT(strstr(out, "-beta") != NULL);
    EXPECT(strstr(out, "+BETA") != NULL);
    free(out);

    char *got = read_file(path);
    EXPECT_STR_EQ(got, "alpha\nBETA\ngamma\n");
    free(got);
    free(path);
}

static void test_edit_applies_edits_in_order(void)
{
    char *dir = t_tempdir();
    char *path = seed_file(dir, "f.txt", "alpha\nbeta\ngamma\n");

    char *out = run_edits(path, "[{\"old_string\":\"alpha\",\"new_string\":\"ALPHA\"},"
                                "{\"old_string\":\"ALPHA\\nbeta\",\"new_string\":\"one\"},"
                                "{\"old_string\":\"gamma\",\"new_string\":\"two\"}]");
    EXPECT(strstr(out, "+one") != NULL);
    EXPECT(strstr(out, "+two") != NULL);
    free(out);

    char *got = read_file(path);
    EXPECT_STR_EQ(got, "one\ntwo\n");
    free(got);
    free(path);
}

static void test_edit_failing_edit_applies_none(void)
{
    char *dir = t_tempdir();
    char *path = seed_file(dir, "f.txt", "alpha\nbeta\n");

    char *out = run_edits(path, "[{\"old_string\":\"alpha\",\"new_string\":\"ALPHA\"},"
                                "{\"old_string\":\"zzz\",\"new_string\":\"q\"}]");
    EXPECT_STR_EQ(out, "edits[1]: 'old_string' not found in file after the earlier edits; no "
                       "edits were applied");
    free(out);

    char *got = read_file(path);
    EXPECT_STR_EQ(got, "alpha\nbeta\n");
    free(got);
    free(path);
}

static void test_edit_unchanged_edit_keeps_the_batch(void)
{
    char *dir = t_tempdir();
    char *path = seed_file(dir, "f.txt", "alpha\nbeta\n");

    char *out = run_edits(path, "[{\"old_string\":\"alpha\",\"new_string\":\"ALPHA\"},"
                                "{\"old_string\":\"beta\",\"new_string\":\"beta\"}]");
    EXPECT(strstr(out, "+ALPHA") != NULL);
    free(out);

    char *got = read_file(path);
    EXPECT_STR_EQ(got, "ALPHA\nbeta\n");
    free(got);
    free(path);
}

static void test_edit_reports_an_unchanged_file(void)
{
    char *dir = t_tempdir();
    char *path = seed_file(dir, "f.txt", "alpha\n");

    char *out = run_edits(path, "[{\"old_string\":\"alpha\",\"new_string\":\"ALPHA\"},"
                                "{\"old_string\":\"ALPHA\",\"new_string\":\"alpha\"}]");
    EXPECT(strstr(out, "unchanged") != NULL);
    free(out);

    char *got = read_file(path);
    EXPECT_STR_EQ(got, "alpha\n");
    free(got);
    free(path);
}

static void test_edit_refuses_growth_past_the_cap(void)
{
    char *dir = t_tempdir();
    char *original = xmalloc(1101);
    memset(original, 'a', 1100);
    original[1100] = '\0';
    char *path = seed_file(dir, "f.txt", original);

    /* 1100 bytes, then 64 times that, then 256 times again: past 16 MiB only at the last edit. */
    char *b64 = xmalloc(65);
    char *c256 = xmalloc(257);
    memset(b64, 'b', 64);
    memset(c256, 'c', 256);
    b64[64] = c256[256] = '\0';
    char *edits = xasprintf("[{\"old_string\":\"a\",\"new_string\":\"%s\",\"replace_all\":true},"
                            "{\"old_string\":\"b\",\"new_string\":\"%s\",\"replace_all\":true}]",
                            b64, c256);
    char *out = run_edits(path, edits);
    EXPECT(strstr(out, "edits[1]: the result would be larger than") != NULL);
    free(out);

    char *got = read_file(path);
    EXPECT_STR_EQ(got, original);
    free(got);
    free(edits);
    free(c256);
    free(b64);
    free(path);
    free(original);
}

static void test_edit_no_match(void)
{
    char *dir = t_tempdir();
    char *path = seed_file(dir, "f.txt", "alpha\n");

    char *out = run_edits(path, "[{\"old_string\":\"zzz\",\"new_string\":\"q\"}]");
    EXPECT_STR_EQ(out, "edits[0]: 'old_string' not found in file");
    free(out);

    char *got = read_file(path);
    EXPECT_STR_EQ(got, "alpha\n");
    free(got);
    free(path);
}

static void test_edit_multi_match_requires_replace_all(void)
{
    char *dir = t_tempdir();
    char *path = seed_file(dir, "f.txt", "foo\nfoo\nfoo\n");

    char *out = run_edits(path, "[{\"old_string\":\"foo\",\"new_string\":\"bar\"}]");
    EXPECT(strstr(out, "matches 3 places") != NULL);
    free(out);

    char *got = read_file(path);
    EXPECT_STR_EQ(got, "foo\nfoo\nfoo\n");
    free(got);
    free(path);
}

static void test_edit_replace_all(void)
{
    char *dir = t_tempdir();
    char *path = seed_file(dir, "f.txt", "foo\nfoo\nfoo\n");

    char *out =
        run_edits(path, "[{\"old_string\":\"foo\",\"new_string\":\"bar\",\"replace_all\":true}]");
    EXPECT(strstr(out, "+bar") != NULL);
    free(out);

    char *got = read_file(path);
    EXPECT_STR_EQ(got, "bar\nbar\nbar\n");
    free(got);
    free(path);
}

static void test_edit_deletes_entire_content(void)
{
    char *dir = t_tempdir();
    char *path = seed_file(dir, "f.txt", "delete me");

    char *out = run_edits(path, "[{\"old_string\":\"delete me\",\"new_string\":\"\"}]");
    EXPECT(strstr(out, "-delete me") != NULL);
    free(out);

    char *got = read_file(path);
    EXPECT_STR_EQ(got, "");
    free(got);
    free(path);
}

static void test_edit_multiline_match(void)
{
    char *dir = t_tempdir();
    char *path = seed_file(dir, "f.c", "int main(void)\n{\n\treturn 0;\n}\n");

    char *out = run_edits(
        path, "[{\"old_string\":\"\\treturn 0;\\n\",\"new_string\":\"\\treturn 42;\\n\"}]");
    EXPECT(strstr(out, "-\treturn 0;") != NULL);
    EXPECT(strstr(out, "+\treturn 42;") != NULL);
    free(out);

    char *got = read_file(path);
    EXPECT_STR_EQ(got, "int main(void)\n{\n\treturn 42;\n}\n");
    free(got);
    free(path);
}

static void test_edit_refuses_fifo(void)
{
    /* A blocking read from a writer-less FIFO never returns, so reject it as non-regular before
     * reading. */
    char *dir = t_tempdir();
    char *path = xasprintf("%s/pipe", dir);
    EXPECT(mkfifo(path, 0644) == 0);

    char *out = run_edits(path, "[{\"old_string\":\"a\",\"new_string\":\"b\"}]");
    EXPECT(strstr(out, "not a regular file") != NULL);
    free(out);

    struct stat st;
    EXPECT(stat(path, &st) == 0);
    EXPECT(S_ISFIFO(st.st_mode));
    free(path);
}

static void test_edit_nonexistent_file(void)
{
    char *out =
        run_edits("/nonexistent/hax/edit/path", "[{\"old_string\":\"a\",\"new_string\":\"b\"}]");
    EXPECT(strstr(out, "error reading") != NULL);
    free(out);
}

int main(void)
{
    test_edit_missing_path();
    test_edit_missing_edits();
    test_edit_takes_one_shape();
    test_edit_empty_edits();
    test_edit_edits_must_be_an_array();
    test_edit_single_edit_beside_path();
    test_edit_invalid_items();
    test_edit_unique_match();
    test_edit_applies_edits_in_order();
    test_edit_failing_edit_applies_none();
    test_edit_unchanged_edit_keeps_the_batch();
    test_edit_reports_an_unchanged_file();
    test_edit_refuses_growth_past_the_cap();
    test_edit_no_match();
    test_edit_multi_match_requires_replace_all();
    test_edit_replace_all();
    test_edit_deletes_entire_content();
    test_edit_multiline_match();
    test_edit_refuses_fifo();
    test_edit_nonexistent_file();
    T_REPORT();
}
