/* SPDX-License-Identifier: MIT */
#include "md_cli.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "diag.h"
#include "render/ctrl_strip.h"
#include "render/markdown.h"
#include "render/md_print.h"
#include "system/fd.h"
#include "terminal/theme.h"
#include "terminal/width.h"
#include "text/utf8_sanitize.h"

/* Formatting renders the whole document at once; unformatted output streams without a limit. */
#define FORMAT_INPUT_CAP ((size_t)16 * 1024 * 1024)

/* Return the descriptor to read, which the caller closes unless it is stdin, or -1 after a
 * diagnostic. */
static int open_input(const char *path, const char *name)
{
    if (!path) {
        /* Typed input has no use here, and waiting for it would look like a hang. */
        if (isatty(STDIN_FILENO)) {
            hax_err("--md requires a file or piped stdin");
            return -1;
        }
        return STDIN_FILENO;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        hax_err("cannot read %s: %s", name, strerror(errno));
    return fd;
}

static int is_blank(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (s[i] != ' ' && s[i] != '\t' && s[i] != '\r' && s[i] != '\n')
            return 0;
    return 1;
}

static int print_formatted(int fd, const char *name)
{
    size_t len = 0;
    int truncated = 0;
    char *text = fd_read_all(fd, FORMAT_INPUT_CAP, FD_READ_WAIT, &len, &truncated);
    if (!text) {
        hax_err("cannot read %s: %s", name, strerror(errno));
        return 1;
    }
    if (truncated) {
        hax_err("%s is larger than %zu MiB", name, FORMAT_INPUT_CAP >> 20);
        free(text);
        return 1;
    }
    /* A preset's own tint marks its model's replies, and this document is not one. */
    theme_tint_ignore_preset();
    /* A pipe has no edge to keep a column clear of, so its width is the setting alone. */
    int to_terminal = isatty(STDOUT_FILENO);
    int width = to_terminal ? md_cols() : display_width();
    /* On a terminal, a blank line on each side sets the document apart from the prompt and the
     * output around it. */
    int padded = to_terminal && !is_blank(text, len);
    if (padded)
        fputc('\n', stdout);
    md_print(stdout, text, len, width);
    if (padded)
        fputc('\n', stdout);
    free(text);
    return 0;
}

/* A terminal shown the text unformatted still gets no control sequences from it, 8-bit ones
 * included, as the input is untrusted; a pipe or file gets every byte. */
static int copy_through(int fd, const char *name, int to_terminal)
{
    char chunk[16 * 1024];
    char stripped[sizeof(chunk)];
    char visible[UTF8_SANITIZE_FEED_MAX(sizeof(chunk))];
    struct ctrl_strip strip;
    struct utf8_sanitizer sanitizer;
    ctrl_strip_init(&strip);
    utf8_sanitizer_init(&sanitizer);

    for (;;) {
        ssize_t got = read(fd, chunk, sizeof(chunk));
        if (got < 0 && errno == EINTR)
            continue;
        /* A launcher may leave stdin nonblocking; a pause is not the end. */
        if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) && fd_wait_readable(fd, -1) > 0)
            continue;
        if (got < 0) {
            hax_err("cannot read %s: %s", name, strerror(errno));
            return 1;
        }

        const char *out = chunk;
        size_t out_len = (size_t)got;
        if (to_terminal) {
            size_t stripped_len = ctrl_strip_feed(&strip, chunk, out_len, stripped);
            out_len = got > 0 ? utf8_sanitizer_feed(&sanitizer, stripped, stripped_len, visible)
                              : utf8_sanitizer_flush(&sanitizer, visible);
            out = visible;
        }
        /* Each chunk goes out as it arrives, as a live pipeline expects; a failed write is
         * reported by the caller's stream check. */
        if (fwrite(out, 1, out_len, stdout) != out_len || fflush(stdout) == EOF || got == 0)
            return 0;
    }
}

/* Whether the input is the very file stdout writes to, which copying would never finish and
 * formatting would overwrite. */
static int input_is_output(int fd)
{
    struct stat input, output;
    return fstat(fd, &input) == 0 && fstat(STDOUT_FILENO, &output) == 0 && S_ISREG(input.st_mode) &&
           input.st_dev == output.st_dev && input.st_ino == output.st_ino;
}

int md_cli_run(const char *path, int always)
{
    if (path && strcmp(path, "-") == 0)
        path = NULL;
    const char *name = path ? path : "stdin";
    int fd = open_input(path, name);
    if (fd < 0)
        return 1;

    int status;
    if (input_is_output(fd)) {
        hax_err("%s is also the output", name);
        status = 1;
    } else if (always || md_stdout_formatted()) {
        status = print_formatted(fd, name);
    } else {
        status = copy_through(fd, name, isatty(STDOUT_FILENO));
    }
    if (fd != STDIN_FILENO)
        close(fd);

    if (fflush(stdout) == EOF || ferror(stdout)) {
        hax_err("cannot write output: %s", strerror(errno));
        return 1;
    }
    return status;
}
