/* SPDX-License-Identifier: MIT */
#include "probe_fixture.h"

#include "provider.h"
#include "xalloc.h"

int probe_fixture_port;

static void parse_context(const char *body, const char *model, struct model_info *info)
{
    (void)body;
    (void)model;
    info->context = PROBE_FIXTURE_CONTEXT;
}

int probe_fixture_hook(struct provider *provider, const char *model, struct model_probe *probe)
{
    (void)provider;
    (void)model;
    probe->url = xasprintf("http://127.0.0.1:%d/props", probe_fixture_port);
    probe->timeout_s = 5;
    probe->parse = parse_context;
    return 0;
}
