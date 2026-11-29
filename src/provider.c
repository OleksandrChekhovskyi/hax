/* SPDX-License-Identifier: MIT */
#include "provider.h"

#include <jansson.h>
#include <stdlib.h>
#include <string.h>

#include "item.h"
#include "xalloc.h"
#include "text/json_scan.h"

enum provider_cap provider_cap_listed(const json_t *list, const char *value)
{
    if (!json_is_array(list))
        return PROVIDER_CAP_UNKNOWN;
    size_t index;
    json_t *member;
    json_array_foreach(list, index, member)
    {
        const char *text = json_string_value(member);
        if (text && strcmp(text, value) == 0)
            return PROVIDER_CAP_YES;
    }
    return PROVIDER_CAP_NO;
}

void model_info_init(struct model_info *info)
{
    memset(info, 0, sizeof(*info));
    info->cost_input = -1;
    info->cost_cache_read = -1;
    info->cost_output = -1;
    info->cost_cache_write = -1;
    info->cost_cache_write_1h = -1;
}

void model_info_copy(struct model_info *dst, const struct model_info *src)
{
    *dst = *src;
    dst->id = src->id ? xstrdup(src->id) : NULL;
    dst->description = src->description ? xstrdup(src->description) : NULL;
}

void model_info_clear(struct model_info *info)
{
    free(info->id);
    free(info->description);
    memset(info, 0, sizeof(*info));
}

void model_info_free(struct model_info *models, size_t n_models)
{
    if (!models)
        return;
    for (size_t i = 0; i < n_models; i++)
        model_info_clear(&models[i]);
    free(models);
}

void model_probe_parse(const struct model_probe *probe, const char *body, const char *model,
                       struct model_info *out, char ***ids)
{
    if (ids)
        *ids = NULL;
    if (probe->parse) {
        probe->parse(body, model, out);
        return;
    }

    /* Listings can run to megabytes once tree-parsed, so parse one entry at a time. */
    struct json_scan_entry list;
    struct json_scan entries;
    if (json_scan_find(body, probe->list_member ? probe->list_member : "data", &list) != 1 ||
        json_scan_array(&entries, list.value) != 0)
        return;
    const char *id_member = probe->id_member ? probe->id_member : "id";
    char **listed = NULL;
    size_t listed_count = 0;
    size_t listed_capacity = 0;
    int found = 0;
    struct json_scan_entry element;
    int scanned;
    while ((scanned = json_scan_next(&entries, &element)) == 1) {
        json_t *entry = json_scan_load(&element);
        if (!entry) {
            scanned = -1;
            break;
        }
        const char *id = json_string_value(json_object_get(entry, id_member));
        if (id && model && probe->parse_entry && !found && strcmp(id, model) == 0) {
            probe->parse_entry(entry, out);
            found = 1;
        }
        if (ids && id && *id && !(probe->entry_hidden && probe->entry_hidden(entry))) {
            /* Room for the terminator. */
            if (listed_count + 1 >= listed_capacity) {
                listed_capacity = listed_capacity ? listed_capacity * 2 : 64;
                listed = xrealloc(listed, listed_capacity * sizeof(*listed));
            }
            listed[listed_count++] = xstrdup(id);
        }
        json_decref(entry);
        if (found && !ids)
            break;
    }

    if (!ids)
        return;
    if (listed)
        listed[listed_count] = NULL;
    /* A partial listing would pass for the whole one. */
    if (scanned < 0)
        string_array_free(listed);
    else
        *ids = listed;
}

void model_probe_clear(struct model_probe *probe)
{
    if (!probe)
        return;
    free(probe->url);
    string_array_free(probe->headers);
    memset(probe, 0, sizeof(*probe));
}

const char *provider_canonical_id(const char *name)
{
    /* Former id of the llamacpp provider ('.' clashes with the config key path separator). */
    if (name && strcmp(name, "llama.cpp") == 0)
        return "llamacpp";
    return name;
}

const char *provider_stable_id(const struct provider *provider)
{
    return provider->id && *provider->id ? provider->id : provider->name;
}

int provider_provenance_matches(const struct item *item, const char *provider, const char *model)
{
    if (!item->provider || !item->model || !provider || !model)
        return 0;
    return strcmp(provider_canonical_id(item->provider), provider_canonical_id(provider)) == 0 &&
           strcmp(item->model, model) == 0;
}

void provider_availability_clear(struct provider_availability *availability)
{
    if (!availability)
        return;
    free(availability->reason);
    free(availability->url);
    string_array_free(availability->headers);
    memset(availability, 0, sizeof(*availability));
}
