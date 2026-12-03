/* SPDX-License-Identifier: MIT */
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "config.h"
#include "harness.h"
#include "loopback.h"
#include "output.h"
#include "commands/usage.h"
#include "providers/registry.h"

#define OPENCODE_USAGE_BODY                                                                        \
    "{\"usage\":{\"weekly\":{\"status\":\"ok\",\"percent\":54,"                                    \
    "\"resetsAt\":\"2026-08-24T00:00:00.969Z\"}}}"

struct usage_call {
    const struct provider_def *def;
    int status;
};

static void run_usage(void *user)
{
    struct usage_call *call = user;
    call->status = usage_cli_run(call->def);
}

/* Give opencode-go credentials and a loopback endpoint serving one usage report. Returns 0, or -1
 * with nothing to stop. */
static int serve_opencode_usage(struct loopback *server)
{
    loopback_reply_ok(server, 0, OPENCODE_USAGE_BODY);
    int port = loopback_start(server);
    EXPECT(port > 0);
    if (port <= 0) {
        loopback_stop(server);
        return -1;
    }

    char base_url[64];
    snprintf(base_url, sizeof(base_url), "http://127.0.0.1:%d", port);
    config_set_override("providers.opencode-go.base_url", base_url);
    config_set_override("providers.opencode-go.api_key", "sk-go");
    return 0;
}

static void stop_opencode_usage(struct loopback *server)
{
    config_set_override("providers.opencode-go.api_key", NULL);
    config_set_override("providers.opencode-go.base_url", NULL);
    loopback_stop(server);
}

/* Of the providers that report usage, only the one with credentials is queried. */
static void test_every_provider_reports_those_with_credentials(void)
{
    struct loopback server = {0};
    if (serve_opencode_usage(&server) != 0)
        return;

    struct usage_call call = {0};
    char *output = t_capture_stdout(run_usage, &call);
    EXPECT(call.status == 0);
    EXPECT(strncmp(output, "opencode-go\n  weekly ", strlen("opencode-go\n  weekly ")) == 0);
    EXPECT(strstr(output, " 54% used · resets ") != NULL);
    free(output);

    stop_opencode_usage(&server);
}

static void test_unwritable_report_fails(void)
{
    /* Writes to a read-only descriptor fail everywhere, unlike /dev/full, which macOS lacks. */
    int readonly_fd = open("/dev/null", O_RDONLY);
    EXPECT(readonly_fd >= 0);
    struct loopback server = {0};
    if (serve_opencode_usage(&server) != 0) {
        close(readonly_fd);
        return;
    }

    fflush(stdout);
    int saved_fd = dup(STDOUT_FILENO);
    dup2(readonly_fd, STDOUT_FILENO);
    int status = usage_cli_run(NULL);
    dup2(saved_fd, STDOUT_FILENO);
    close(saved_fd);
    close(readonly_fd);
    clearerr(stdout);
    EXPECT(status == 1);

    stop_opencode_usage(&server);
}

/* Rejected from the def alone: llama.cpp's construction would already query its server. */
static void test_unsupported_provider_is_not_constructed(void)
{
    struct loopback listener = {0};
    int port = loopback_listen(&listener);
    EXPECT(port > 0);
    if (port <= 0)
        return;

    char port_text[16];
    snprintf(port_text, sizeof(port_text), "%d", port);
    config_set_override("providers.llamacpp.port", port_text);
    EXPECT(usage_cli_run(provider_find("llamacpp")) == 1);
    struct pollfd pending = {.fd = listener.listener_fd, .events = POLLIN};
    EXPECT(poll(&pending, 1, 0) == 0);

    config_set_override("providers.llamacpp.port", NULL);
    loopback_stop(&listener);
}

int main(void)
{
    test_every_provider_reports_those_with_credentials();
    test_unwritable_report_fails();
    test_unsupported_provider_is_not_constructed();
    T_REPORT();
}
