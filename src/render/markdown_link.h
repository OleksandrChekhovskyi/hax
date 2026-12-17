/* SPDX-License-Identifier: MIT */
#ifndef HAX_RENDER_MARKDOWN_LINK_H
#define HAX_RENDER_MARKDOWN_LINK_H

#include <stddef.h>

#include "buf.h"

/* Pure link syntax for the Markdown renderer. Scanners return 1 for a link, 0 for literal text, or
 * -1 when more input could still decide; final resolves against EOF instead. */

/* Length of an http(s) scheme at s, matched case-insensitively; 0 when absent, or -1 when more
 * input could still complete one. */
int md_link_scheme_length(const char *s, size_t n, int final);

/* Trim trailing punctuation that binds to prose rather than a bare URL in s[start, end). */
size_t md_link_trim_end(const char *s, size_t start, size_t end);

/* `<url>` with a web URL at s[0]; *end is the offset of `>`. */
int md_link_scan_autolink(const char *s, size_t n, int final, size_t *end);

/* Offsets into the scanned text of `[label](target)`. */
struct md_inline_link {
    size_t label_end;    /* `]` */
    size_t target_start; /* after `(` */
    size_t target_end;   /* closing `)` */
};

/* `[label](target)` at s[0]. The label stays on its line and holds no unescaped `[` outside a code
 * span; the target is non-empty, without whitespace, and may hold balanced parentheses. */
int md_link_scan_inline(const char *s, size_t n, int final, struct md_inline_link *link);

enum md_link_kind {
    MD_LINK_WEB,   /* http(s) URL */
    MD_LINK_FILE,  /* path, relative or absolute */
    MD_LINK_OTHER, /* `#anchor` or another scheme, such as `mailto:` */
};

enum md_link_kind md_link_kind(const char *target, size_t n);

/* Append a file target to out as a reference: `./` dropped and a `#L5` or `#L5-L9` anchor written
 * as `:5` or `:5-9`. Return 1 when the label names the same file, as its path or trailing path
 * components with an optional `:line`, in which case the label's line replaces the target's. */
int md_link_file_reference(const char *target, size_t target_len, const char *label,
                           size_t label_len, struct buf *out);

#endif /* HAX_RENDER_MARKDOWN_LINK_H */
