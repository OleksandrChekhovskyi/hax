/* SPDX-License-Identifier: MIT */
#include "terminal/pager.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#include "xalloc.h"
#include "system/fs.h"
#include "system/spawn.h"

/* Without -R, less prints SGR as the literal text "ESC[1m", and a $PAGER naming it routinely omits
 * the option. It goes directly after the command word: appending would hand it to the last stage
 * of a pipeline, or place it past a `--`. Repeating the user's own -R is harmless. */
static char *with_color(const char *command)
{
    char *head = fs_shell_head(command);
    if (!head)
        return xstrdup(command);
    const char *name = strrchr(head, '/');
    name = name ? name + 1 : head;
    size_t head_end = strspn(command, " \t") + strlen(head);
    char *colored = strcmp(name, "less") == 0
                        ? xasprintf("%.*s -R%s", (int)head_end, command, command + head_end)
                        : xstrdup(command);
    free(head);
    return colored;
}

/* Fall back to `more` (passes SGR through) since minimal installs often lack less. A broken $PAGER
 * is an error, not a fallback trigger — silently substituting would hide it. */
static char *pager_command(char **error)
{
    static const char *const FALLBACKS[] = {"less", "more"};

    const char *configured = getenv("PAGER");
    if (configured && *configured) {
        if (fs_shell_head_resolves(configured))
            return with_color(configured);
        *error =
            xasprintf("$PAGER (%s) not found — fix it, or unset it to use a fallback", configured);
        return NULL;
    }
    for (size_t i = 0; i < sizeof(FALLBACKS) / sizeof(FALLBACKS[0]); i++) {
        char *found = fs_which(FALLBACKS[i]);
        if (found) {
            free(found);
            return with_color(FALLBACKS[i]);
        }
    }
    *error = xstrdup("no pager found — install less or set $PAGER");
    return NULL;
}

/* The command is resolved before forking: `sh -c` on a missing pager exits 127 only after the
 * caller has written its content into a dead pipe. */
int pager_open(struct spawn_pipe *pager, char **error)
{
    char *command = pager_command(error);
    if (!command)
        return -1;
    /* The text is arbitrary UTF-8: a pager that cannot decode it escapes the body itself, not
     * merely the decorations around it. */
    command = spawn_shell_cmd_force_utf8(command);
    /* Pager signals stay in the child; an early quit must become EPIPE, not end the caller. */
    int rc = spawn_pipe_open_write(pager, command);
    if (rc < 0)
        *error = xasprintf("cannot start the pager: %s", strerror(errno));
    free(command);
    return rc;
}
