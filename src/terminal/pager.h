/* SPDX-License-Identifier: MIT */
#ifndef HAX_TERMINAL_PAGER_H
#define HAX_TERMINAL_PAGER_H

#include "system/spawn.h"

/* Start the user's pager reading from `pager->stream`: $PAGER when set, otherwise less, falling
 * back to more. less is given -R so that styled text shows as styling, and the pager decodes
 * UTF-8 whatever the locale. Close it with spawn_pipe_close(), which waits for the reader to quit.
 * Returns 0, or -1 with an allocated message saying what is wrong in *error. */
int pager_open(struct spawn_pipe *pager, char **error);

#endif /* HAX_TERMINAL_PAGER_H */
