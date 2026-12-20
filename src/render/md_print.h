/* SPDX-License-Identifier: MIT */
#ifndef HAX_RENDER_MD_PRINT_H
#define HAX_RENDER_MD_PRINT_H

#include <stddef.h>
#include <stdio.h>

/* Whether Markdown written to stdout is formatted: stdout is a terminal other than a dumb one,
 * and the markdown setting is on. */
int md_stdout_formatted(void);

/* Write a complete Markdown document to `out`, formatted and wrapped at `width` columns, with no
 * cursor movement. edge_cols is as for md_new(). The text is untrusted: its escape sequences and
 * controls are dropped and invalid UTF-8 is replaced. Blank lines around it are dropped, and
 * nonempty output ends with exactly one newline. */
void md_print(FILE *out, const char *text, size_t len, int width, int edge_cols);

#endif /* HAX_RENDER_MD_PRINT_H */
