/* SPDX-License-Identifier: MIT */
#ifndef HAX_PROVIDERS_RESPONSES_BODY_H
#define HAX_PROVIDERS_RESPONSES_BODY_H

#include <jansson.h>

#include "provider.h"

/* Request-body construction for the OpenAI Responses dialect. */

/* Where the system prompt travels. Every Responses server accepts top-level `instructions`, but
 * OpenAI models from GPT-6.2 on never cache it; a leading developer message caches. */
enum responses_system_message {
    RESPONSES_SYSTEM_INSTRUCTIONS = 0, /* top-level `instructions` */
    RESPONSES_SYSTEM_DEVELOPER,        /* developer message leading `input` */
};

/* NULL, empty, and unknown values return `fallback`; unknown values also warn. */
enum responses_system_message
responses_system_message_parse(const char *value, enum responses_system_message fallback);

/* Translate transcript items into a newly allocated Responses API input array. Encrypted reasoning
 * is replayed only when its provider/model stamp matches the current request. Tool-result images
 * become input_image parts when `image_input` is nonzero, or text placeholders when it is zero. The
 * caller must json_decref the returned array. */
json_t *responses_build_input_items(const struct item *items, size_t n_items, const char *provider,
                                    const char *model, int image_input);

/* Build the newly allocated Responses API tool array; function schemas are flat, not nested under
 * a "function" object as in Chat Completions. The caller must json_decref it. */
json_t *responses_build_tools(const struct tool_def *tools, size_t n_tools);

struct wire_body_opts; /* wire.h */

/* Assemble the protocol-level Responses request: model, stream, store, the system prompt, input,
 * tools, and the reasoning block. Reasoning is requested with encrypted content so the model can
 * carry a chain of thought across the tool calls of one turn, which the backend returns only for
 * an unstored response. `opts` may be NULL, which omits the prompt_cache_key and sends the system
 * prompt as `instructions`. Callers add their own auth-, routing-, and vendor-specific fields, and
 * must json_decref the result. */
json_t *responses_build_body(const struct context *context, const char *provider, const char *model,
                             const struct wire_body_opts *opts);

#endif /* HAX_PROVIDERS_RESPONSES_BODY_H */
