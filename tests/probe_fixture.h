/* SPDX-License-Identifier: MIT */
#ifndef HAX_TESTS_PROBE_FIXTURE_H
#define HAX_TESTS_PROBE_FIXTURE_H

struct model_probe;
struct provider;

/* The context window probe_fixture_hook reports, whatever the server replies. */
#define PROBE_FIXTURE_CONTEXT 1000000

/* Loopback port the hook's probe requests; set before the provider refreshes its metadata. */
extern int probe_fixture_port;

/* A provider probe_model hook for tests: requests /props from probe_fixture_port, so a held
 * loopback server keeps the probe in flight. */
int probe_fixture_hook(struct provider *provider, const char *model, struct model_probe *probe);

#endif /* HAX_TESTS_PROBE_FIXTURE_H */
