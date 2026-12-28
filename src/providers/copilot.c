/* SPDX-License-Identifier: MIT */
#include "providers/copilot.h"

#include <jansson.h>
#include <stdlib.h>
#include <string.h>

#include "diag.h"
#include "effort.h"
#include "provider.h"
#include "xalloc.h"
#include "providers/openai_models.h"
#include "transport/http.h"

char *copilot_parse_account_url(const json_t *reply)
{
    const json_t *viewer = json_object_get(json_object_get(reply, "data"), "viewer");
    const json_t *endpoints = json_object_get(viewer, "copilotEndpoints");
    const json_t *api = json_object_get(endpoints, "api");
    const char *url = json_string_value(api);
    if (!url)
        return NULL;

    /* This URL receives the GitHub credential. Match the entire origin, not a host suffix
     * in an unparsed URL. Data-residency hosts need a separate trust policy. */
    static const char *const ORIGINS[] = {
        "https://api.githubcopilot.com",
        "https://api.individual.githubcopilot.com",
        "https://api.business.githubcopilot.com",
        "https://api.enterprise.githubcopilot.com",
    };
    size_t len = json_string_length(api);
    if (len > 0 && url[len - 1] == '/')
        len--;
    for (size_t i = 0; i < sizeof(ORIGINS) / sizeof(ORIGINS[0]); i++)
        if (len == strlen(ORIGINS[i]) && memcmp(url, ORIGINS[i], len) == 0)
            return xstrdup(ORIGINS[i]);
    return NULL;
}

char *copilot_account_url(const char *token)
{
    if (strpbrk(token, "\r\n")) {
        hax_err("GitHub Copilot: provide one token in COPILOT_GITHUB_TOKEN");
        return NULL;
    }
    static const char QUERY[] = "{\"query\":\"query { viewer { copilotEndpoints { api } } }\"}";
    char *authorization = xasprintf("Authorization: Bearer %s", token);
    const char *headers[] = {authorization, "Accept: application/json", NULL};
    char *body = NULL;
    long status = 0;
    int result = http_post("https://api.github.com/graphql", headers, "application/json", QUERY,
                           sizeof(QUERY) - 1, 5, 64 * 1024, NULL, NULL, &body, &status);
    free(authorization);
    char *url = NULL;
    if (result == 0 && status == 200 && body) {
        json_t *reply = json_loads(body, 0, NULL);
        url = copilot_parse_account_url(reply);
        json_decref(reply);
    }
    free(body);
    if (!url) {
        if (status == 401 || status == 403 || status == 200)
            hax_err("GitHub Copilot: no supported account endpoint; check your token, seat, and "
                    "organization policy");
        else if (status)
            hax_err("GitHub Copilot: account discovery failed (HTTP %ld)", status);
        else
            hax_err("GitHub Copilot: cannot reach GitHub for account discovery");
    }
    return url;
}

static const struct model_route UNAVAILABLE;
static const struct model_route CHAT = {"openai-completions", "/chat/completions"};
static const struct model_route RESPONSES = {"openai-responses", "/responses"};
static const struct model_route MESSAGES = {"anthropic-messages", "/v1/messages"};

static const struct model_route *model_route(const json_t *entry)
{
    const json_t *capabilities = json_object_get(entry, "capabilities");
    const char *type = json_string_value(json_object_get(capabilities, "type"));
    const json_t *policy = json_object_get(entry, "policy");
    const char *state = json_string_value(json_object_get(policy, "state"));
    if (!type || strcmp(type, "chat") != 0 || (state && strcmp(state, "enabled") != 0))
        return &UNAVAILABLE;

    const json_t *endpoints = json_object_get(entry, "supported_endpoints");
    if (provider_cap_listed(endpoints, MESSAGES.path) == PROVIDER_CAP_YES)
        return &MESSAGES;
    if (provider_cap_listed(endpoints, RESPONSES.path) == PROVIDER_CAP_YES)
        return &RESPONSES;
    /* Older chat entries omit the list. Do not guess when a list names only other endpoints. */
    if (!endpoints || provider_cap_listed(endpoints, CHAT.path) == PROVIDER_CAP_YES)
        return &CHAT;
    return &UNAVAILABLE;
}

static enum provider_cap bool_cap(const json_t *value)
{
    if (!json_is_boolean(value))
        return PROVIDER_CAP_UNKNOWN;
    return json_is_true(value) ? PROVIDER_CAP_YES : PROVIDER_CAP_NO;
}

void copilot_parse_model(const json_t *entry, struct model_info *info)
{
    const json_t *capabilities = json_object_get(entry, "capabilities");
    info->route = model_route(entry);
    const json_t *limits = json_object_get(capabilities, "limits");
    json_int_t context = json_integer_value(json_object_get(limits, "max_context_window_tokens"));
    json_int_t output = json_integer_value(json_object_get(limits, "max_output_tokens"));
    if (context > 0)
        info->context = (long)context;
    if (output > 0)
        info->max_output = (long)output;

    const json_t *supports = json_object_get(capabilities, "supports");
    info->image_input = bool_cap(json_object_get(supports, "vision"));
    info->tools = bool_cap(json_object_get(supports, "tool_calls"));
    const json_t *levels = json_object_get(supports, "reasoning_effort");
    if (json_is_array(levels)) {
        info->efforts.known = 1;
        size_t index;
        json_t *level;
        json_array_foreach(levels, index, level)
            effort_set_add(&info->efforts, json_string_value(level));
    }
}

static int model_is_hidden(const json_t *entry)
{
    return model_route(entry) == &UNAVAILABLE;
}

int copilot_probe_model(struct provider *provider, const char *model, struct model_probe *probe)
{
    int result = openai_probe_model(provider, model, probe);
    if (result == 0)
        probe->entry_hidden = model_is_hidden;
    return result;
}

int copilot_list_models(struct provider *provider, struct model_info **models, size_t *n_models,
                        char **error, http_tick_cb tick, void *tick_user)
{
    if (openai_list_models(provider, models, n_models, error, tick, tick_user) != 0)
        return -1;

    size_t count = 0;
    for (size_t i = 0; i < *n_models; i++) {
        struct model_info *info = &(*models)[i];
        if (!info->route || !info->route->api) {
            model_info_clear(info);
        } else {
            if (count != i)
                (*models)[count] = *info;
            count++;
        }
    }
    *n_models = count;
    return 0;
}
