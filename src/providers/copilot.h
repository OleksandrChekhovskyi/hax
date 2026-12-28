/* SPDX-License-Identifier: MIT */
#ifndef HAX_PROVIDERS_COPILOT_H
#define HAX_PROVIDERS_COPILOT_H

#include <jansson.h>

#include "provider.h"

/* Return the owned account URL or NULL after reporting a discovery failure. */
char *copilot_account_url(const char *token);

/* Return an owned HTTPS API origin from a GitHub GraphQL reply, or NULL if untrusted. */
char *copilot_parse_account_url(const json_t *reply);

void copilot_parse_model(const json_t *entry, struct model_info *info);
int copilot_probe_model(struct provider *provider, const char *model, struct model_probe *probe);
int copilot_list_models(struct provider *provider, struct model_info **models, size_t *n_models,
                        char **error, http_tick_cb tick, void *tick_user);

#endif /* HAX_PROVIDERS_COPILOT_H */
