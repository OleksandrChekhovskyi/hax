/* SPDX-License-Identifier: MIT */
#include "item.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "xalloc.h"

char *item_image_placeholder(const struct item_image *image)
{
    /* Padding can overstate the decoded size by at most two bytes, which is
     * immaterial at the displayed precision. */
    size_t bytes = image->data_b64 ? strlen(image->data_b64) / 4 * 3 : 0;
    char size[32];

    if (bytes >= 1024 * 1024)
        snprintf(size, sizeof(size), "%.1f MiB", (double)bytes / (1024 * 1024));
    else if (bytes >= 1024)
        snprintf(size, sizeof(size), "%.1f KiB", (double)bytes / 1024);
    else
        snprintf(size, sizeof(size), "%zu bytes", bytes);

    const char *mime = image->mime ? image->mime : "image";
    if (image->width > 0 && image->height > 0)
        return xasprintf("[image: %s, %ldx%ld, %s]", mime, image->width, image->height, size);
    return xasprintf("[image: %s, %s]", mime, size);
}

size_t items_image_base64_bytes(const struct item *items, size_t n_items)
{
    size_t total = 0;

    for (size_t i = 0; i < n_items; i++)
        for (size_t j = 0; j < items[i].n_images; j++)
            total += items[i].images[j].data_b64 ? strlen(items[i].images[j].data_b64) : 0;
    return total;
}

size_t items_image_count(const struct item *items, size_t n_items)
{
    size_t total = 0;

    for (size_t i = 0; i < n_items; i++)
        total += items[i].n_images;
    return total;
}

#define TOKEN_ESTIMATE_BYTES 4

static size_t text_bytes(const char *text)
{
    return text ? strlen(text) : 0;
}

long bytes_token_estimate(size_t bytes)
{
    return (long)((bytes + TOKEN_ESTIMATE_BYTES - 1) / TOKEN_ESTIMATE_BYTES);
}

long text_token_estimate(const char *text)
{
    return bytes_token_estimate(text_bytes(text));
}

long items_token_estimate(const struct item *items, size_t n_items)
{
    size_t bytes = 0;
    long tokens = 0;

    for (size_t i = 0; i < n_items; i++) {
        const struct item *item = &items[i];
        bytes += text_bytes(item->text) + text_bytes(item->tool_name) +
                 text_bytes(item->tool_arguments_json) + text_bytes(item->output) +
                 text_bytes(item->reasoning_text);
        tokens += (long)item->n_images * ITEM_IMAGE_TOKEN_ESTIMATE;
    }
    return tokens + bytes_token_estimate(bytes);
}

size_t items_context_floor(const struct item *items, size_t n_items)
{
    for (size_t i = n_items; i-- > 0;)
        if (items[i].kind == ITEM_USER_MESSAGE && items[i].origin == ITEM_ORIGIN_COMPACT_SEED)
            return i;
    return 0;
}

int item_is_typed_prompt(const struct item *item)
{
    return item->kind == ITEM_USER_MESSAGE && item->origin == ITEM_ORIGIN_NONE;
}

size_t items_user_turn_cut(const struct item *items, size_t n_items, size_t keep_user_turns)
{
    size_t prompts_seen = 0;
    for (size_t i = 0; i < n_items; i++) {
        if (!item_is_typed_prompt(&items[i]))
            continue;
        if (prompts_seen == keep_user_turns)
            return i > 0 && items[i - 1].kind == ITEM_TURN_BOUNDARY ? i - 1 : i;
        prompts_seen++;
    }
    return n_items;
}

void item_free(struct item *item)
{
    if (!item)
        return;

    free(item->text);
    free(item->call_id);
    free(item->tool_name);
    free(item->tool_arguments_json);
    free(item->output);
    for (size_t i = 0; i < item->n_images; i++) {
        free(item->images[i].mime);
        free(item->images[i].data_b64);
    }
    free(item->images);
    free(item->reasoning_json);
    free(item->reasoning_text);
    free(item->reasoning_field);
    free(item->provider);
    free(item->model);
    turn_usage_free(item->usage);
    memset(item, 0, sizeof(*item));
}

void turn_usage_free(struct turn_usage *usage)
{
    if (!usage)
        return;
    free(usage->provenance.provider_label);
    free(usage->provenance.model_label);
    free(usage->provenance.effort);
    free(usage->provenance.served_model);
    free(usage->provenance.route);
    free(usage->provenance.response_id);
    free(usage);
}
