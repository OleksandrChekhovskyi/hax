/* SPDX-License-Identifier: MIT */
#ifndef HAX_MD_CLI_H
#define HAX_MD_CLI_H

/* --md: print the Markdown file at `path`, or stdin when `path` is NULL or "-", formatted when
 * `always` is set or md_stdout_formatted() says so. Otherwise a pipe or file gets it unchanged,
 * and a terminal without its control sequences. Returns the exit status. */
int md_cli_run(const char *path, int always);

#endif /* HAX_MD_CLI_H */
