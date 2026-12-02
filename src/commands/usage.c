/* SPDX-License-Identifier: MIT */
#include "commands/usage.h"

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "agent.h"
#include "buf.h"
#include "diag.h"
#include "provider.h"
#include "select.h"
#include "providers/registry.h"
#include "terminal/ui.h"

void usage_command(struct agent_state *state)
{
    struct provider *provider = state->provider;
    if (!provider) {
        ui_note("no provider selected — use /provider to choose one first");
        return;
    }
    if (!provider->query_usage) {
        ui_note("/usage is not supported by the %s provider",
                provider->name ? provider->name : "?");
        return;
    }
    provider->query_usage(provider);
}

/* Reliable without constructing: the generic constructor installs the def's hook. */
static int def_reports_usage(const struct provider_def *def)
{
    return def->query_usage != NULL;
}

static void report_no_usage_provider(const struct provider_def *const *defs, size_t count)
{
    struct buf names;
    buf_init(&names);
    for (size_t i = 0; i < count; i++) {
        if (!def_reports_usage(defs[i]))
            continue;
        if (names.len > 0)
            buf_append_str(&names, ", ");
        buf_append_str(&names, defs[i]->id);
    }
    hax_err("none of the providers that report usage has credentials: %s",
            names.data ? names.data : "none");
    buf_free(&names);
}

/* Returns the exit status; on failure, the constructor or the report has said why. */
static int report_provider(const struct provider_def *def)
{
    struct provider *provider = provider_construct_unwarmed(def);
    if (!provider)
        return 1;

    int result = provider->query_usage(provider) == 0 ? 0 : 1;
    provider->destroy(provider);
    /* Keeps reports in order with stderr diagnostics when both go to one file. */
    fflush(stdout);
    return result;
}

static int report_every_provider(void)
{
    size_t count = 0;
    const struct provider_def *const *defs = provider_all(&count);
    int reports = 0;
    int failed = 0;

    /* Once stdout fails, further reports are lost, and their requests would replace the errno that
     * explains the failure. */
    for (size_t i = 0; i < count && !ferror(stdout); i++) {
        if (!def_reports_usage(defs[i]) || !provider_available(defs[i], NULL))
            continue;
        if (reports++ > 0)
            putchar('\n');
        failed |= report_provider(defs[i]);
    }

    if (reports == 0) {
        report_no_usage_provider(defs, count);
        return 1;
    }
    return failed;
}

int usage_cli_run(const struct provider_def *def)
{
    /* Before construction, which may already contact the provider. */
    if (def && !def_reports_usage(def)) {
        hax_err("--usage is not supported by the %s provider", provider_display_name(def));
        return 1;
    }

    int result = def ? report_provider(def) : report_every_provider();
    if (fflush(stdout) == EOF || ferror(stdout)) {
        hax_err("cannot write the usage report: %s", strerror(errno));
        return 1;
    }
    return result;
}
