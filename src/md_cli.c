/* SPDX-License-Identifier: MIT */
#include "md_cli.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h> // IWYU pragma: keep

#include "diag.h"
#include "render/ctrl_strip.h"
#include "render/markdown.h"
#include "render/md_print.h"
#include "system/fd.h"
#include "system/spawn.h"
#include "terminal/pager.h"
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

/* Whether the document is paged: it leaves no row free below it on the terminal, where the shell
 * prompt goes next. A dumb terminal cannot run a pager, and without a controlling terminal one
 * cannot read keys: less would show the first screen and quit. */
static int should_page(const char *formatted, size_t len)
{
    const char *terminal_type = getenv("TERM");
    if (terminal_type && strcmp(terminal_type, "dumb") == 0)
        return 0;
    int keyboard = open("/dev/tty", O_RDONLY | O_CLOEXEC);
    if (keyboard < 0)
        return 0;
    close(keyboard);
    size_t screen_rows = (size_t)term_height();
    return styled_text_rows(formatted, len, term_width()) >= screen_rows;
}

/* The reason follows the document, as printed first it would scroll out of view. */
static void print_without_pager(const char *formatted, size_t len, const char *reason)
{
    fwrite(formatted, 1, len, stdout);
    fflush(stdout);
    hax_warn("%s", reason);
}

static void page(const char *formatted, size_t len)
{
    /* git's choice when $LESS is unset: quit at once should the document fit after all (F), show
     * styling (R), and keep the last screen in view on quitting rather than restore the one from
     * before (X). */
    setenv("LESS", "FRX", 0);
    struct spawn_pipe pager;
    char *error = NULL;
    if (pager_open(&pager, &error) < 0) {
        print_without_pager(formatted, len, error);
        free(error);
        return;
    }
    /* Quitting the pager before the end makes the rest of the write fail, which needs no report. */
    fwrite(formatted, 1, len, pager.stream);
    int status = spawn_pipe_close(&pager);
    /* POSIX shell statuses for a command that could not run. pager_open checks only that the
     * command resolves, not that it runs, as a wrapper script for a missing pager does not. */
    if (status >= 0 && WIFEXITED(status) &&
        (WEXITSTATUS(status) == 126 || WEXITSTATUS(status) == 127))
        print_without_pager(formatted, len, "the pager failed to start");
}

/* Format the document into an allocated buffer, held whole so its height can decide on paging.
 * Returns -1 with errno set, and nothing to free, when the buffer cannot hold it. */
static int format_for_terminal(const char *text, size_t len, char **formatted,
                               size_t *formatted_len)
{
    *formatted = NULL;
    FILE *out = open_memstream(formatted, formatted_len);
    if (!out)
        return -1;
    /* A blank line on each side sets the document apart from the prompt and the output around
     * it. */
    int padded = !is_blank(text, len);
    if (padded)
        fputc('\n', out);
    md_print(out, text, len, md_cols(), term_width());
    if (padded)
        fputc('\n', out);
    int failed = ferror(out);
    if (fclose(out) != 0 || failed) {
        free(*formatted);
        *formatted = NULL;
        return -1;
    }
    return 0;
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
    if (!isatty(STDOUT_FILENO)) {
        /* A pipe has no edge to keep a column clear of, so its width is the setting alone. */
        md_print(stdout, text, len, display_width(), 0);
        free(text);
        return 0;
    }
    char *formatted = NULL;
    size_t formatted_len = 0;
    int formatted_ok = format_for_terminal(text, len, &formatted, &formatted_len) == 0;
    free(text);
    if (!formatted_ok) {
        hax_err("cannot format %s: %s", name, strerror(errno));
        return 1;
    }
    if (should_page(formatted, formatted_len))
        page(formatted, formatted_len);
    else
        fwrite(formatted, 1, formatted_len, stdout);
    free(formatted);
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
