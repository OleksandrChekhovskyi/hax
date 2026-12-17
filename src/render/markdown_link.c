/* SPDX-License-Identifier: MIT */
#include "render/markdown_link.h"

#include <string.h>
#include <strings.h>

#include "buf.h"

#define EN_DASH "\xe2\x80\x93"

static int is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static int is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static int is_alpha(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

int md_link_scheme_length(const char *s, size_t n, int final)
{
    static const char *const SCHEMES[] = {"https://", "http://"};
    int incomplete = 0;
    for (size_t k = 0; k < sizeof(SCHEMES) / sizeof(SCHEMES[0]); k++) {
        size_t len = strlen(SCHEMES[k]);
        if (n >= len) {
            if (strncasecmp(s, SCHEMES[k], len) == 0)
                return (int)len;
        } else if (strncasecmp(s, SCHEMES[k], n) == 0) {
            incomplete = 1;
        }
    }
    return (incomplete && !final) ? -1 : 0;
}

static char bracket_opener(char closer)
{
    switch (closer) {
    case ')':
        return '(';
    case ']':
        return '[';
    case '}':
        return '{';
    }
    return 0;
}

/* A close bracket stays only while the URL still contains an unmatched opener, so parenthesized
 * path segments, IPv6 hosts, and query arrays survive but a wrapping bracket does not. */
size_t md_link_trim_end(const char *s, size_t start, size_t end)
{
    while (end > start) {
        char c = s[end - 1];
        if (strchr(".,;:!?*_'\"", c)) {
            end--;
            continue;
        }
        char opener = bracket_opener(c);
        if (opener) {
            int depth = 0;
            for (size_t k = start; k < end - 1; k++) {
                if (s[k] == opener)
                    depth++;
                else if (s[k] == c)
                    depth--;
            }
            if (depth <= 0) {
                end--;
                continue;
            }
        }
        break;
    }
    return end;
}

int md_link_scan_autolink(const char *s, size_t n, int final, size_t *end)
{
    int scheme = md_link_scheme_length(s + 1, n - 1, final);
    if (scheme <= 0)
        return scheme;
    size_t k = 1 + (size_t)scheme;
    while (k < n && s[k] != '>') {
        if (is_space(s[k]) || s[k] == '<')
            return 0;
        k++;
    }
    if (k >= n)
        return final ? 0 : -1;
    if (k == 1 + (size_t)scheme)
        return 0;
    *end = k;
    return 1;
}

int md_link_scan_inline(const char *s, size_t n, int final, struct md_inline_link *link)
{
    int undecided = final ? 0 : -1;
    size_t k = 1;
    while (k < n && s[k] != ']') {
        if (s[k] == '\n' || s[k] == '[')
            return 0;
        if (s[k] == '\\' && k + 1 < n && s[k + 1] != '\n') {
            k += 2;
            continue;
        }
        if (s[k] == '`') {
            k++;
            while (k < n && s[k] != '`' && s[k] != '\n')
                k++;
            if (k >= n)
                return undecided;
            if (s[k] == '\n')
                return 0;
        }
        k++;
    }
    if (k + 1 >= n)
        return undecided;
    if (s[k + 1] != '(')
        return 0;
    link->label_end = k;
    link->target_start = k + 2;
    int depth = 0;
    for (k += 2; k < n; k++) {
        if (is_space(s[k]) || s[k] == '<' || s[k] == '>')
            return 0;
        if (s[k] == '(') {
            depth++;
        } else if (s[k] == ')') {
            if (depth == 0)
                break;
            depth--;
        }
    }
    if (k >= n)
        return undecided;
    if (k == link->target_start)
        return 0;
    link->target_end = k;
    return 1;
}

/* After its first letter, a URI scheme may also hold digits, `+`, `-`, and `.`. */
static int is_scheme_char(char c)
{
    return is_alpha(c) || is_digit(c) || c == '+' || c == '-' || c == '.';
}

enum md_link_kind md_link_kind(const char *target, size_t n)
{
    if (md_link_scheme_length(target, n, 1) > 0)
        return MD_LINK_WEB;
    if (n > 0 && target[0] == '#')
        return MD_LINK_OTHER;
    /* Paths can look like a scheme, as in `Makefile:11` or `main.c:5`, so a digit after the colon
     * marks a path's line, and a scheme of more than letters needs `://`. */
    size_t k = 0;
    int letters_only = 1;
    while (k < n && (is_alpha(target[k]) || (k > 0 && is_scheme_char(target[k])))) {
        letters_only &= is_alpha(target[k]);
        k++;
    }
    if (k == 0 || k >= n || target[k] != ':')
        return MD_LINK_FILE;
    if (letters_only ? !(k + 1 < n && is_digit(target[k + 1]))
                     : n - k >= 3 && memcmp(target + k, "://", 3) == 0)
        return MD_LINK_OTHER;
    return MD_LINK_FILE;
}

/* A bare `./` stays, as it is the whole path. */
static void skip_dot_slash(const char **s, size_t *n)
{
    if (*n > 2 && (*s)[0] == '.' && (*s)[1] == '/') {
        *s += 2;
        *n -= 2;
    }
}

/* Length of a trailing `:5` or `:5-9` in s, colon included, or 0. Models also write the range
 * with an en dash. */
static size_t line_suffix_length(const char *s, size_t n)
{
    size_t k = n;
    while (k > 0 && is_digit(s[k - 1]))
        k--;
    if (k == n)
        return 0;
    size_t last_digits = k;
    if (k >= 1 && s[k - 1] == '-')
        k--;
    else if (k >= 3 && memcmp(s + k - 3, EN_DASH, 3) == 0)
        k -= 3;
    if (k != last_digits) {
        size_t separator = k;
        while (k > 0 && is_digit(s[k - 1]))
            k--;
        if (k == separator)
            return 0;
    }
    if (k == 0 || s[k - 1] != ':')
        return 0;
    return n - (k - 1);
}

/* `L5`, `L5-L9`, or `L5-9`, as code hosts anchor lines. */
static int is_line_anchor(const char *s, size_t n)
{
    size_t k = 0;
    if (k >= n || s[k] != 'L')
        return 0;
    size_t digits = ++k;
    while (k < n && is_digit(s[k]))
        k++;
    if (k == digits)
        return 0;
    if (k == n)
        return 1;
    if (s[k] != '-')
        return 0;
    k++;
    if (k < n && s[k] == 'L')
        k++;
    digits = k;
    while (k < n && is_digit(s[k]))
        k++;
    return k > digits && k == n;
}

/* Whether suffix is all of path or its trailing `/`-separated components. */
static int ends_with_components(const char *path, size_t path_len, const char *suffix,
                                size_t suffix_len)
{
    if (suffix_len == 0 || suffix_len > path_len)
        return 0;
    size_t start = path_len - suffix_len;
    return memcmp(path + start, suffix, suffix_len) == 0 && (start == 0 || path[start - 1] == '/');
}

int md_link_file_reference(const char *target, size_t target_len, const char *label,
                           size_t label_len, struct buf *out)
{
    skip_dot_slash(&target, &target_len);
    const char *hash = memchr(target, '#', target_len);
    size_t path_len = hash ? (size_t)(hash - target) : target_len;
    size_t anchor_len = hash ? target_len - path_len - 1 : 0;
    int anchor_is_line = hash && is_line_anchor(hash + 1, anchor_len);
    size_t target_suffix = hash ? 0 : line_suffix_length(target, target_len);
    path_len -= target_suffix;

    if (label_len >= 2 && label[0] == '`' && label[label_len - 1] == '`') {
        label++;
        label_len -= 2;
    }
    skip_dot_slash(&label, &label_len);
    size_t label_suffix = line_suffix_length(label, label_len);
    int names_file = ends_with_components(target, path_len, label, label_len - label_suffix);

    buf_append(out, target, path_len);
    if (names_file && label_suffix && (!hash || anchor_is_line)) {
        /* The label shows the lines meant, which the target may abbreviate to the first. */
        buf_append(out, label + label_len - label_suffix, label_suffix);
    } else if (anchor_is_line) {
        buf_append(out, ":", 1);
        for (size_t k = 1; k <= anchor_len; k++)
            if (hash[k] != 'L')
                buf_append(out, hash + k, 1);
    } else if (hash) {
        buf_append(out, hash, anchor_len + 1);
    } else if (target_suffix) {
        buf_append(out, target + path_len, target_suffix);
    }
    return names_file;
}
