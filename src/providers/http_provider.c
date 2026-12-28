/* SPDX-License-Identifier: MIT */
#include "providers/http_provider.h"

#include <fnmatch.h>
#include <jansson.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "catalog.h"
#include "config.h"
#include "diag.h"
#include "effort.h"
#include "item.h"
#include "model_meta.h"
#include "provider.h"
#include "xalloc.h"
#include "providers/anthropic_body.h"
#include "providers/anthropic_models.h"
#include "providers/chat_body.h"
#include "providers/openai_models.h"
#include "providers/provider_config.h"
#include "providers/registry.h"
#include "providers/responses_body.h"
#include "providers/stream_retry.h"
#include "providers/wire.h"
#include "text/placeholder.h"
#include "text/url.h"
#include "transport/api_error.h"
#include "transport/http.h"

#define MESSAGES_DEFAULT_VERSION    "2023-06-01"
#define MESSAGES_DEFAULT_MAX_TOKENS 32000

/* The dialect of the provider's model-metadata side — the /models listing and probe, and the
 * auth scheme those requests use. A property of the endpoint, not of the per-model request
 * wire: a mixed-protocol gateway serves one catalog shape however each model is spoken to. */
enum http_metadata_api {
    HTTP_METADATA_OPENAI,    /* flat {"data": [...]} list, Bearer auth */
    HTTP_METADATA_ANTHROPIC, /* cursor-paginated list, x-api-key + version auth */
};

/* One <prefix>.model_apis member: models matching the glob speak `wire`. */
struct wire_rule {
    char *pattern;
    const struct wire *wire;
};

/* A thinking_mode value: a pinned Messages mode, or metadata-following with `mode` as the
 * fallback for models the catalog lacks. */
struct thinking_setting {
    int follow_catalog;
    enum anthropic_thinking_mode mode;
};

/* Whether every assistant message carries the replay member, empty when there is no reasoning. */
enum reasoning_requirement {
    REASONING_OPTIONAL,
    REASONING_PER_MODEL, /* required where the catalog names the model's member */
    REASONING_REQUIRED,
};

struct http_provider {
    struct provider base;
    char *base_url;
    char *api_key;
    char *name;
    char *catalog_id;
    char *endpoint; /* for the default wire; other wires derive theirs per request */
    char *config_prefix;
    const struct wire *wire;          /* default; wire_rules and catalog hints override per model */
    const struct wire *metadata_wire; /* auth scheme for /models and probe requests */
    struct wire_rule *wire_rules;
    size_t n_wire_rules;
    int catalog_wires;
    int bearer_auth;
    int require_model_route;
    char *version; /* anthropic-version; sent on Messages requests */
    int send_cache_key;
    enum responses_system_message system_message;
    int request_cost;
    enum chat_cache_mode cache_mode; /* chat only */
    char *cache_ttl;
    /* The replay before per-model catalog hints, which yield only to a pinned (configured) one. */
    struct chat_reasoning_replay reasoning_replay;
    int reasoning_replay_pinned;
    enum reasoning_requirement reasoning_required;
    char *reasoning_field; /* owns reasoning_replay.field */
    enum chat_reasoning_format reasoning_format;
    struct thinking_setting thinking; /* the def's; providers.<id>.thinking_mode overrides */
    int strict_signatures;
    char **extra_headers; /* "Name: value" templates; {session_id} expands per request */
    json_t *extra_body;
    char **overflow_phrases;      /* NULL-terminated, or NULL */
    struct http_auth_source auth; /* zeroed ops: the api_key authenticates requests */
    /* A probe skipped on stale credentials, relaunched after the next authenticated stream. */
    int probe_deferred;
    char *default_model;
    char *default_effort;

    const char *length_hint;    /* borrowed for the provider lifetime */
    const char *const *efforts; /* borrowed, or aliases owned_efforts */
    const char **owned_efforts; /* owned array of borrowed strings; NULL when not narrowed */
    size_t n_efforts;
    http_parse_model_cb parse_model;
};

/* `out` is always set: an unset value is auto, and an unrecognized one is auto with -1. */
static int thinking_setting_parse(const char *value, struct thinking_setting *out)
{
    *out = (struct thinking_setting){.follow_catalog = 1, .mode = ANTHROPIC_THINKING_BUDGET};
    if (!value || !*value || strcasecmp(value, "auto") == 0)
        return 0;
    if (strcasecmp(value, "prefer-adaptive") == 0) {
        out->mode = ANTHROPIC_THINKING_ADAPTIVE;
        return 0;
    }
    int mode = anthropic_thinking_mode_parse(value);
    if (mode < 0)
        return -1;
    *out = (struct thinking_setting){.mode = (enum anthropic_thinking_mode)mode};
    return 0;
}

/* The configured thinking_mode when set and recognized, else the def's. */
static struct thinking_setting effective_thinking(const struct http_provider *provider)
{
    const char *configured = config_scoped_str(provider->config_prefix, "thinking_mode");
    struct thinking_setting setting;
    if (configured && *configured && thinking_setting_parse(configured, &setting) == 0)
        return setting;
    return provider->thinking;
}

static enum anthropic_thinking_mode resolve_thinking_mode(const struct http_provider *provider,
                                                          const char *model, const char *effort)
{
    /* Messages has no "none" effort value: it means no reasoning, which is thinking off. */
    if (effort && strcmp(effort, "none") == 0)
        return ANTHROPIC_THINKING_OFF;
    const char *configured = config_scoped_str(provider->config_prefix, "thinking_mode");
    struct thinking_setting setting;
    if (configured && *configured && thinking_setting_parse(configured, &setting) != 0)
        hax_warn("unknown thinking_mode '%s' (auto/prefer-adaptive/adaptive/budget/off) — "
                 "using default",
                 configured);
    setting = effective_thinking(provider);
    if (!setting.follow_catalog)
        return setting.mode;
    /* Listed effort levels mean the model steers thinking by effort, which Messages spells as
     * adaptive; a settled ladder without them is a budget-only model, which rejects adaptive
     * even when an effort accepted before the metadata landed is still selected. */
    struct effort_set levels;
    if (model_meta_efforts(&provider->base, model, &levels))
        return levels.count > 0 ? ANTHROPIC_THINKING_ADAPTIVE : ANTHROPIC_THINKING_BUDGET;
    /* Unsettled: a selected effort still needs adaptive thinking to be expressed. */
    if (effort && *effort)
        return ANTHROPIC_THINKING_ADAPTIVE;
    return setting.mode;
}

int http_provider_max_tokens(struct provider *base, const char *model)
{
    struct http_provider *provider = (struct http_provider *)base;
    int configured = 0;
    int user_set = 0;
    if (provider->config_prefix) {
        char *key = xasprintf("%s.max_tokens", provider->config_prefix);
        configured = config_int(key);
        user_set = strcmp(config_source(key), "default") != 0;
        free(key);
    }

    long model_limit = model_meta_max_output(base, model);
    if (user_set && configured > 0)
        return model_limit > 0 && configured > model_limit ? (int)model_limit : configured;
    if (model_limit > 0)
        return (int)model_limit;
    return configured > 0 ? configured : MESSAGES_DEFAULT_MAX_TOKENS;
}

/* Owned NULL-terminated headers; free with string_array_free. Credentials come from the auth
 * source when the provider has one, otherwise the auth scheme follows the wire: Bearer for the
 * OpenAI family, x-api-key plus the version header for Messages. Streaming requests add the
 * SSE Accept and the JSON Content-Type. `session_id` fills the extra headers' placeholders and
 * reaches the auth source. */
static char **build_headers(const struct http_provider *provider, const struct wire *wire,
                            int streaming, const char *session_id)
{
    char **extra = provider_headers_expand(provider->extra_headers, session_id);
    if (provider->auth.ops) {
        char **credentials =
            provider->auth.ops->headers(provider->auth.state, session_id, streaming);
        const char *fixed[3];
        size_t n_fixed = 0;
        if (streaming) {
            fixed[n_fixed++] = "Accept: text/event-stream";
            fixed[n_fixed++] = "Content-Type: application/json";
        }
        fixed[n_fixed] = NULL;
        char **fixed_and_extra = string_array_concat(fixed, (const char *const *)extra);
        char **headers = string_array_concat((const char *const *)credentials,
                                             (const char *const *)fixed_and_extra);
        string_array_free(fixed_and_extra);
        string_array_free(credentials);
        string_array_free(extra);
        return headers;
    }

    char *auth = NULL;
    char *version = NULL;
    if (wire == &WIRE_ANTHROPIC_MESSAGES)
        version = xasprintf("anthropic-version: %s", provider->version);
    if (provider->api_key) {
        const char *scheme = wire == &WIRE_ANTHROPIC_MESSAGES && !provider->bearer_auth
                                 ? "x-api-key: "
                                 : "Authorization: Bearer ";
        auth = xasprintf("%s%s", scheme, provider->api_key);
    }

    const char *fixed[5];
    size_t n_fixed = 0;
    if (auth)
        fixed[n_fixed++] = auth;
    if (version)
        fixed[n_fixed++] = version;
    if (streaming) {
        fixed[n_fixed++] = "Accept: text/event-stream";
        fixed[n_fixed++] = "Content-Type: application/json";
    }
    fixed[n_fixed] = NULL;

    char **headers = string_array_concat(fixed, (const char *const *)extra);
    string_array_free(extra);
    free(auth);
    free(version);
    return headers;
}

struct http_stream {
    struct http_provider *provider;
    const struct wire *wire; /* resolved for this request's model */
    const char *session_id;  /* the request's affinity id, never NULL */
    struct chat_cache_plan cache;
    union wire_events events;
    long output_cap;    /* the output cap the request carries, or 0 */
    int auth_retried;   /* per-stream guard for the auth source's unauthorized recovery */
    stream_cb callback; /* the caller's; receives errors classified */
    void *callback_user;
};

static char **stream_build_headers(void *ctx)
{
    struct http_stream *stream = ctx;
    return build_headers(stream->provider, stream->wire, 1, stream->session_id);
}

static void stream_parser_init(void *ctx, stream_cb callback, void *callback_user)
{
    struct http_stream *stream = ctx;
    struct wire_events_opts opts = {
        .length_hint = stream->provider->length_hint,
        .cache_write_1h = stream->cache.writes_bill_1h,
    };
    stream->wire->events_init(&stream->events, callback, callback_user, &opts);
}

static int handle_sse_data(const char *event_name, const char *data, void *user)
{
    struct http_stream *stream = user;
    stream->wire->events_feed(&stream->events, event_name, data);
    return 0;
}

static void stream_parser_finalize(void *ctx)
{
    struct http_stream *stream = ctx;
    stream->wire->events_finalize(&stream->events);
}

static void stream_parser_free(void *ctx)
{
    struct http_stream *stream = ctx;
    stream->wire->events_free(&stream->events);
}

static int stream_parser_complete(void *ctx)
{
    struct http_stream *stream = ctx;
    return stream->wire->events_complete(&stream->events);
}

static const struct stream_usage *stream_parser_usage(void *ctx)
{
    struct http_stream *stream = ctx;
    if (!stream->wire->events_usage)
        return NULL;
    return stream->wire->events_usage(&stream->events);
}

/* Rejections from the transport and failures inside the stream both pass here. What the wording
 * means is provider policy, which the wires and the transport do not carry. */
static int classify_stream_error(const struct stream_event *event, void *user)
{
    struct http_stream *stream = user;
    if (event->kind != EV_ERROR)
        return stream->callback(event, stream->callback_user);

    struct stream_event classified = *event;
    classified.u.error.kind =
        api_error_classify(event->u.error.http_status, event->u.error.code, event->u.error.detail,
                           (const char *const *)stream->provider->overflow_phrases);
    /* Servers report a full window and an output cap with the same stop reason, so only a reply
     * that ended exactly at the cap sent surely stopped at it; one past it shows another cap was
     * enforced. If the window ran out on that same token, the reply would still stop at the cap
     * after shortening. */
    const struct stream_usage *usage = event->u.error.usage;
    if (classified.u.error.kind == API_ERROR_LENGTH_LIMIT && stream->output_cap > 0 && usage &&
        usage->output_tokens == stream->output_cap)
        classified.u.error.kind = API_ERROR_OUTPUT_CAP;
    return stream->callback(&classified, stream->callback_user);
}

/* extra_body overrides the cap hax built; a value of 0 or less sets no cap. */
static long request_output_cap(const struct wire *wire, const json_t *extra_body, long built)
{
    for (const char *const *member = wire->output_cap_members; *member; member++) {
        json_t *value = json_object_get(extra_body, *member);
        if (json_is_integer(value))
            return json_integer_value(value) > 0 ? (long)json_integer_value(value) : 0;
    }
    return built;
}

static int stream_auth_recover(void *ctx, long http_status, http_tick_cb tick, void *tick_user)
{
    struct http_stream *stream = ctx;
    return http_status == 401 &&
           stream->provider->auth.ops->recover(stream->provider->auth.state, &stream->auth_retried,
                                               tick, tick_user);
}

static char *stream_auth_error_message(void *ctx, long http_status, const char *error_body)
{
    (void)error_body;
    struct http_stream *stream = ctx;
    if (http_status != 401)
        return NULL;
    return stream->provider->auth.ops->unauthorized_message(stream->provider->auth.state);
}

/* The wire `model` speaks: the first matching model_apis rule, else the catalog hint on a
 * catalog-routed provider, else the provider default. NULL means the catalog knows the model
 * needs a protocol hax does not implement; the caller reports it instead of guessing. */
static const struct wire *resolve_model_wire(struct http_provider *provider, const char *model)
{
    for (size_t i = 0; i < provider->n_wire_rules; i++)
        if (fnmatch(provider->wire_rules[i].pattern, model, 0) == 0)
            return provider->wire_rules[i].wire;

    if (provider->catalog_wires) {
        const char *provider_id = provider_stable_id(&provider->base);
        struct catalog_entry entry;
        catalog_lookup(provider_id, provider->catalog_id, model, &entry);
        if (entry.api)
            return wire_find(entry.api);
    }
    return provider->wire;
}

/* Precedence: a pinned setting, the catalog's per-model hint, the def default, then each item's
 * recorded member. The field is borrowed from static storage or the provider.
 *
 * Unless configured otherwise, a hint naming the member also makes it required. Such a model's
 * chat template renders an empty member exactly like a missing one, so the empty member costs
 * nothing, while some of these endpoints reject a tool loop whose messages lack it. */
static struct chat_reasoning_replay
resolve_model_reasoning_replay(const struct http_provider *provider, const char *model)
{
    struct chat_reasoning_replay replay = provider->reasoning_replay;
    struct catalog_entry entry;
    catalog_lookup(provider_stable_id(&provider->base), provider->catalog_id, model, &entry);
    if (!provider->reasoning_replay_pinned) {
        /* A per-model hint against replay cannot waive what the endpoint requires. */
        if (entry.interleaved_field)
            replay = (struct chat_reasoning_replay){.mode = CHAT_REPLAY_FIELD,
                                                    .field = entry.interleaved_field};
        else if (entry.interleaved_declared && provider->reasoning_required != REASONING_REQUIRED)
            replay = (struct chat_reasoning_replay){.mode = CHAT_REPLAY_OFF};
    }
    replay.required =
        provider->reasoning_required == REASONING_REQUIRED ||
        (provider->reasoning_required == REASONING_PER_MODEL && entry.interleaved_field != NULL);
    return replay;
}

/* Whether a request consults metadata before it is sent: wire routing on a catalog-routed
 * provider, cache planning on chat, thinking mode on Messages. A pure Responses provider
 * consults none. */
static int request_reads_metadata(const struct http_provider *provider)
{
    return provider->catalog_wires || provider->n_wire_rules > 0 ||
           provider->wire != &WIRE_OPENAI_RESPONSES;
}

static const struct model_route *lookup_model_route(struct provider *base, const char *model,
                                                    char **error, http_tick_cb tick,
                                                    void *tick_user)
{
    struct model_info report;
    model_info_init(&report);
    const struct model_route *route = NULL;
    if (model_meta_snapshot(base, &report) && report.id && strcmp(report.id, model) == 0)
        route = report.route;
    model_info_clear(&report);
    if (route)
        return route;

    struct model_info *models = NULL;
    size_t count = 0;
    if (base->list_models(base, &models, &count, error, tick, tick_user) == 0) {
        for (size_t i = 0; i < count; i++) {
            if (strcmp(models[i].id, model) == 0) {
                route = models[i].route;
                model_meta_store(base, &models[i]);
                break;
            }
        }
    }
    model_info_free(models, count);
    return route;
}

static int http_provider_stream(struct provider *base, const struct context *context,
                                const char *model, stream_cb callback, void *callback_user,
                                http_tick_cb tick, void *tick_user)
{
    struct http_provider *provider = (struct http_provider *)base;
    /* Bounded: a router-autoload probe can take minutes, and the request waits for that model
     * anyway. */
    if (provider->require_model_route) {
        model_meta_wait_ms(base, MODEL_META_WAIT_MS, tick, tick_user);
        if (tick && tick(tick_user))
            return -1;
    } else if (request_reads_metadata(provider)) {
        model_meta_wait_ms(base, MODEL_META_WAIT_MS, NULL, NULL);
    }
    char *message = NULL;
    const struct model_route *route = NULL;
    const struct wire *wire = NULL;
    if (provider->require_model_route) {
        route = lookup_model_route(base, model, &message, tick, tick_user);
        if (tick && tick(tick_user)) {
            free(message);
            return -1;
        }
        if (route && route->api)
            wire = wire_find(route->api);
        if (!wire && !message)
            message = xasprintf("model %s is not enabled or has no supported endpoint on %s", model,
                                base->name);
    } else {
        wire = resolve_model_wire(provider, model);
    }
    if (!wire) {
        if (!message)
            message = xasprintf("model %s needs a protocol hax does not support", model);
        struct stream_event error = {.kind = EV_ERROR, .u.error = {.message = message}};
        callback(&error, callback_user);
        free(message);
        return -1;
    }

    if (provider->auth.ops) {
        if (provider->auth.ops->prepare(provider->auth.state, 1, tick, tick_user) != 0) {
            char *message = provider->auth.ops->unauthorized_message(provider->auth.state);
            struct stream_event error = {
                .kind = EV_ERROR,
                .u.error = {.message = message, .http_status = 401},
            };
            callback(&error, callback_user);
            free(message);
            return -1;
        }
        if (provider->probe_deferred) {
            /* Non-blocking: relaunches the background metadata probe now that prepare had its
             * refresh opportunity. Still-stale credentials just defer it again. */
            provider->probe_deferred = 0;
            model_meta_refresh(base, model);
        }
    }

    struct http_stream stream = {
        .provider = provider,
        .wire = wire,
        .session_id = context->session_id ? context->session_id : provider_process_session_id(),
    };
    struct wire_body_opts opts = {
        .extra_body = provider->extra_body,
        .cache_ttl = provider->cache_ttl,
    };

    if (wire == &WIRE_ANTHROPIC_MESSAGES) {
        /* Messages endpoints cache only at explicit breakpoints, so only a configured off
         * omits them. */
        opts.cache_markers = config_scoped_bool_or(provider->config_prefix, "cache", 1);
        opts.max_tokens = http_provider_max_tokens(base, model);
        opts.thinking_mode = resolve_thinking_mode(provider, model, context->effort);
        opts.thinking_budget = config_scoped_int(provider->config_prefix, "thinking_budget");
        opts.show_reasoning = config_bool("show_reasoning");
        opts.allow_empty_signature = !provider->strict_signatures;
    } else {
        struct catalog_entry rates;
        model_meta_rates(base, model, &rates);
        stream.cache = chat_plan_cache(&rates, provider->cache_mode, provider->cache_ttl);
        opts.cache_markers = stream.cache.send_breakpoints;
        opts.session_cache_key = provider->send_cache_key ? stream.session_id : NULL;
        opts.system_message = provider->system_message;
        opts.reasoning_replay = resolve_model_reasoning_replay(provider, model);
        opts.reasoning_format = provider->reasoning_format;
        opts.request_cost = provider->request_cost;
    }

    stream.output_cap = request_output_cap(wire, provider->extra_body, opts.max_tokens);
    char *body = wire_build_body(wire, context, provider_stable_id(base), model, &opts);
    if (!body)
        return -1;

    char *endpoint = route                    ? xasprintf("%s%s", provider->base_url, route->path)
                     : wire != provider->wire ? xasprintf("%s%s", provider->base_url, wire->path)
                                              : NULL;
    struct stream_retry request = {
        .endpoint = endpoint ? endpoint : provider->endpoint,
        .body = body,
        .body_len = strlen(body),
        .ctx = &stream,
        .build_headers = stream_build_headers,
        .parser_init = stream_parser_init,
        .parser_feed = handle_sse_data,
        .parser_finalize = stream_parser_finalize,
        .parser_free = stream_parser_free,
        .parser_complete = stream_parser_complete,
        .parser_usage = stream_parser_usage,
    };
    if (provider->auth.ops) {
        request.recover = stream_auth_recover;
        request.error_message = stream_auth_error_message;
    }
    stream.callback = callback;
    stream.callback_user = callback_user;
    int result = stream_retry_run(&request, classify_stream_error, &stream, tick, tick_user);
    free(endpoint);
    free(body);
    return result;
}

static void http_provider_destroy(struct provider *base)
{
    struct http_provider *provider = (struct http_provider *)base;
    model_meta_release(base);
    if (provider->auth.ops)
        provider->auth.ops->destroy(provider->auth.state);
    free(provider->default_model);
    free(provider->default_effort);
    for (size_t i = 0; i < provider->n_wire_rules; i++)
        free(provider->wire_rules[i].pattern);
    free(provider->wire_rules);
    free(provider->owned_efforts);
    free(provider->base_url);
    free(provider->api_key);
    free(provider->name);
    free(provider->catalog_id);
    free(provider->endpoint);
    free(provider->config_prefix);
    free(provider->version);
    free(provider->cache_ttl);
    free(provider->reasoning_field);
    string_array_free(provider->extra_headers);
    json_decref(provider->extra_body);
    string_array_free(provider->overflow_phrases);
    free(provider);
}

/* The def's api — a pinned def's own, else config overlaid on the def — names the default
 * request protocol; "catalog" declares per-model routing with Chat Completions covering the
 * models the catalog leaves unmapped. `*api_out` receives the resolved name. NULL after
 * reporting an unsupported value. */
static const struct wire *resolve_wire(const struct provider_def *def, const char *prefix,
                                       const char **api_out)
{
    const char *configured = config_scoped_str(prefix, "api");
    if (configured && !*configured)
        configured = NULL;
    const char *api = def->api ? def->api : "openai-completions";
    if (def->pinned) {
        /* Silently accepting the value would fake a switch the pin just refused. */
        if (configured && def->require_model_route)
            hax_warn("provider '%s': api comes from the model listing and cannot be changed",
                     def->id);
        else if (configured)
            hax_warn("provider '%s': api is pinned to %s — use model_apis for per-model "
                     "protocols, or a custom provider",
                     def->id, api);
    } else if (configured) {
        api = configured;
    }
    *api_out = api;
    if (strcasecmp(api, "catalog") == 0)
        return &WIRE_OPENAI_CHAT;
    const struct wire *wire = wire_find(api);
    if (!wire)
        hax_err("provider '%s': unsupported api '%s' "
                "(supported: openai-completions, openai-responses, anthropic-messages, catalog)",
                def->id, api);
    return wire;
}

static enum chat_cache_mode resolve_cache_mode(const char *prefix, const char *def_default)
{
    int configured = config_scoped_tristate(prefix, "cache");
    if (configured >= 0)
        return configured ? CHAT_CACHE_ON : CHAT_CACHE_OFF;
    if (def_default && strcasecmp(def_default, "auto") == 0)
        return CHAT_CACHE_AUTO;
    if (def_default && strcasecmp(def_default, "on") == 0)
        return CHAT_CACHE_ON;
    return CHAT_CACHE_OFF;
}

/* An explicit setting pins the replay, so even "off" survives a catalog hint. "auto" and "on"
 * (the default always replays) ask for default resolution; anything else names a member. */
static void resolve_configured_reasoning_replay(struct http_provider *provider, const char *prefix,
                                                const char *def_default)
{
    const char *configured = config_scoped_str(prefix, "reasoning_roundtrip");
    if (configured && (strcmp(configured, "auto") == 0 || strcmp(configured, "on") == 0 ||
                       strcmp(configured, "1") == 0))
        configured = NULL;

    provider->reasoning_replay_pinned = configured != NULL;
    if (configured &&
        (!*configured || strcmp(configured, "off") == 0 || strcmp(configured, "0") == 0)) {
        provider->reasoning_replay = (struct chat_reasoning_replay){.mode = CHAT_REPLAY_OFF};
        return;
    }
    const char *field = configured ? configured : def_default;
    if (!field) {
        provider->reasoning_replay = (struct chat_reasoning_replay){.mode = CHAT_REPLAY_RECORDED};
        return;
    }
    provider->reasoning_field = xstrdup(field);
    provider->reasoning_replay = (struct chat_reasoning_replay){
        .mode = CHAT_REPLAY_FIELD,
        .field = provider->reasoning_field,
    };
}

static enum reasoning_requirement resolve_reasoning_requirement(const char *prefix,
                                                                int def_required)
{
    int configured = config_scoped_tristate(prefix, "reasoning_required");
    if (configured >= 0)
        return configured ? REASONING_REQUIRED : REASONING_OPTIONAL;
    return def_required ? REASONING_REQUIRED : REASONING_PER_MODEL;
}

/* The required member can be sent only under a known name. A message without reasoning records
 * none, so a recorded replay leaves the requirement unmet unless a catalog hint names it. */
static void warn_unmet_reasoning_requirement(const struct http_provider *provider, const char *name)
{
    if (provider->reasoning_required != REASONING_REQUIRED)
        return;
    if (provider->reasoning_replay_pinned && provider->reasoning_replay.mode == CHAT_REPLAY_OFF)
        hax_warn("provider '%s': reasoning_roundtrip is off, so the reasoning the endpoint "
                 "requires is not sent",
                 name);
    else if (provider->reasoning_replay.mode == CHAT_REPLAY_RECORDED && !provider->catalog_id)
        hax_warn("provider '%s': reasoning_required needs the reasoning field's name — set "
                 "reasoning_roundtrip (e.g. reasoning_content) or catalog_id",
                 name);
}

static size_t http_provider_list_efforts(struct provider *base, const char *const **efforts)
{
    struct http_provider *provider = (struct http_provider *)base;
    if (!provider->efforts || provider->n_efforts == 0)
        return 0;
    /* A budget/off pin rules out the efforts that steer adaptive thinking; an unpinned mode
     * upgrades when one is chosen. Only a pure Messages provider hides the ladder: on a mixed
     * one, models routed to other wires still take it. */
    if (provider->wire == &WIRE_ANTHROPIC_MESSAGES && !provider->n_wire_rules &&
        !provider->catalog_wires) {
        struct thinking_setting setting = effective_thinking(provider);
        if (!setting.follow_catalog && setting.mode != ANTHROPIC_THINKING_ADAPTIVE)
            return 0;
    }
    *efforts = provider->efforts;
    return provider->n_efforts;
}

const char *http_provider_base_url(const struct provider *provider)
{
    return ((const struct http_provider *)provider)->base_url;
}

int http_provider_has_api_key(const struct provider *provider)
{
    return ((const struct http_provider *)provider)->api_key != NULL;
}

const char *http_provider_api_key(const struct provider *provider)
{
    return ((const struct http_provider *)provider)->api_key;
}

char **http_provider_metadata_headers(const struct provider *provider)
{
    const struct http_provider *hp = (const struct http_provider *)provider;
    return build_headers(hp, hp->metadata_wire, 0, provider_process_session_id());
}

char **http_provider_extra_headers(const struct provider *provider)
{
    const struct http_provider *hp = (const struct http_provider *)provider;
    return provider_headers_expand(hp->extra_headers, provider_process_session_id());
}

http_parse_model_cb http_provider_parse_model(const struct provider *provider)
{
    return ((const struct http_provider *)provider)->parse_model;
}

const struct http_auth_source *http_provider_auth(const struct provider *provider)
{
    return &((const struct http_provider *)provider)->auth;
}

void http_provider_defer_probe(struct provider *provider)
{
    ((struct http_provider *)provider)->probe_deferred = 1;
}

void http_provider_prepare_base_url_availability(const char *base_url, const char *api_key,
                                                 char *const *extra_headers,
                                                 struct provider_availability *out)
{
    out->available = 0;
    out->reason = xstrdup("server not reachable");
    out->url = xasprintf("%s/models", base_url);
    out->timeout_s = 2;
    char *authorization =
        api_key && *api_key ? xasprintf("Authorization: Bearer %s", api_key) : NULL;
    const char *fixed[] = {authorization, NULL};
    out->headers = string_array_concat(fixed, (const char *const *)extra_headers);
    free(authorization);
}

#define PORT_PLACEHOLDER "port"

static int def_base_url_port_templated(const struct provider_def *def)
{
    return def->base_url && placeholder_present(def->base_url, PORT_PLACEHOLDER);
}

/* Expand a "{port}" placeholder in a def's default base_url: providers.<name>.port, else the
 * def's own port. Returns the owned expansion, or NULL when the URL carries no placeholder or
 * no port resolves. */
static char *expand_port_template(const struct provider_def *def)
{
    if (!def_base_url_port_templated(def))
        return NULL;
    /* The typed read parses and bounds-checks a registered setting (llamacpp), falling back to
     * its registered default; the range guard covers unregistered ports, so a malformed value
     * degrades to the def's default instead of a malformed URL. */
    char *key = xasprintf("providers.%s.port", def->id);
    int port = config_int(key);
    free(key);
    if (port < 1 || port > 65535)
        port = def->port;
    if (port < 1)
        return NULL;
    char *port_text = xasprintf("%d", port);
    char *url = placeholder_expand(def->base_url, PORT_PLACEHOLDER, port_text);
    free(port_text);
    return url;
}

/* Resolve the def's endpoint: a pinned def's own base_url; otherwise the configured
 * providers.<id>.base_url verbatim, else the def's default with any "{port}" placeholder
 * expanded. Owned; NULL when nothing resolves. The trailing slash is trimmed so
 * "<base>/models" and "<base><wire path>" never double it. */
static char *def_base_url(const struct provider_def *def)
{
    const char *base = def->base_url;
    char *expanded = NULL;
    if (!def->pinned) {
        char *key = xasprintf("providers.%s.base_url", def->id);
        const char *configured = config_str_nonempty(key);
        free(key);
        if (configured) {
            base = configured;
        } else {
            expanded = expand_port_template(def);
            if (expanded)
                base = expanded;
        }
    }
    char *trimmed = base ? url_trim_trailing_slashes(base) : NULL;
    free(expanded);
    return trimmed;
}

void http_provider_availability(const struct provider_def *def, struct provider_availability *out)
{
    char *base = def_base_url(def);
    if (!base) {
        out->available = 0;
        out->reason = xstrdup(def->unconfigured_reason ? def->unconfigured_reason : "no base_url");
        return;
    }

    char *prefix = xasprintf("providers.%s", def->id);
    const char *inline_key = config_scoped_str(prefix, "api_key");
    const char *key_env = def->pinned ? def->api_key_env : config_scoped_str(prefix, "api_key_env");
    if (!def->pinned && (!key_env || !*key_env))
        key_env = def->api_key_env;
    if ((inline_key && *inline_key) || key_env) {
        const char *api_key = provider_api_key(prefix, key_env);
        out->available = api_key != NULL;
        if (!out->available) {
            /* Name the exact variable or key to set. */
            out->reason = key_env ? xasprintf("%s not set", key_env)
                                  : xasprintf("providers.%s.api_key not set", def->id);
        }
    } else if (!def->probe) {
        /* Keyless without a probing def: configuration is the whole check, because a generic
         * endpoint may serve only its completion route and no /models. */
        out->available = 1;
    } else {
        char **extra_headers = provider_extra_headers(prefix);
        http_provider_prepare_base_url_availability(base, NULL, extra_headers, out);
        string_array_free(extra_headers);
    }
    free(prefix);
    free(base);
}

/* A declared <prefix>.model_apis block, valid members or not: routing intent makes the provider
 * a mixed-protocol gateway even when every member is invalid. */
static int wire_rules_declared(const char *prefix)
{
    char *key = xasprintf("%s.model_apis", prefix);
    const json_t *node = config_json_node(key);
    free(key);
    return json_is_object(node) && json_object_size((json_t *)node) > 0;
}

/* Parse <prefix>.model_apis — glob patterns mapped to dialect names, first match winning in
 * written order — into owned rules, dropping invalid members with a warning. */
static void resolve_wire_rules(struct http_provider *provider, const char *prefix)
{
    char *key = xasprintf("%s.model_apis", prefix);
    const json_t *node = config_json_node(key);
    if (node && provider->require_model_route) {
        hax_warn("%s is ignored; routes come from the model listing", key);
        goto out;
    }
    if (node && !json_is_object(node))
        hax_warn("%s must be a JSON object of pattern/dialect members — ignoring it", key);
    if (json_is_object(node)) {
        provider->wire_rules =
            xcalloc(json_object_size((json_t *)node), sizeof(*provider->wire_rules));
        const char *pattern;
        json_t *value;
        json_object_foreach((json_t *)node, pattern, value)
        {
            const struct wire *wire = wire_find(json_string_value(value));
            if (!wire) {
                hax_warn("%s: '%s' needs a dialect value (openai-completions, openai-responses, "
                         "anthropic-messages) — ignoring it",
                         key, pattern);
                continue;
            }
            provider->wire_rules[provider->n_wire_rules].pattern = xstrdup(pattern);
            provider->wire_rules[provider->n_wire_rules].wire = wire;
            provider->n_wire_rules++;
        }
    }
out:
    free(key);
}

/* "openai" or "anthropic" to the enum; -1 for anything else (unset, "auto", a typo). */
static int metadata_api_parse(const char *value)
{
    if (value && strcasecmp(value, "openai") == 0)
        return HTTP_METADATA_OPENAI;
    if (value && strcasecmp(value, "anthropic") == 0)
        return HTTP_METADATA_ANTHROPIC;
    return -1;
}

/* The dialect the def's own metadata hooks were written against: its declared metadata_api,
 * else its default wire's family. */
static enum http_metadata_api def_metadata_api(const struct provider_def *def,
                                               const struct wire *wire)
{
    int declared = metadata_api_parse(def->metadata_api);
    if (declared >= 0)
        return (enum http_metadata_api)declared;
    return wire == &WIRE_ANTHROPIC_MESSAGES ? HTTP_METADATA_ANTHROPIC : HTTP_METADATA_OPENAI;
}

/* An unrecognized value falls back like the other tri-state settings rather than failing
 * construction. */
static enum http_metadata_api resolve_metadata_api(const struct provider_def *def,
                                                   const struct wire *wire, const char *prefix)
{
    const char *configured = config_scoped_str(prefix, "metadata_api");
    int parsed = metadata_api_parse(configured);
    enum http_metadata_api fallback = def_metadata_api(def, wire);
    if (parsed >= 0) {
        if (!def->require_model_route || (enum http_metadata_api)parsed == fallback)
            return (enum http_metadata_api)parsed;
        hax_warn("provider '%s': metadata_api cannot change the dialect of the model listing",
                 def->id);
    } else if (configured && *configured && strcasecmp(configured, "auto") != 0) {
        hax_warn("unknown metadata_api '%s' (openai or anthropic) — using default", configured);
    }
    return fallback;
}

/* A pure Messages provider offers only the efforts its dialect can express. A mixed provider
 * keeps the full ladder for models routed to other wires; per-model metadata narrows the rest. */
static void narrow_messages_efforts(struct http_provider *provider)
{
    if (provider->wire != &WIRE_ANTHROPIC_MESSAGES || provider->n_wire_rules > 0 ||
        provider->catalog_wires || provider->n_efforts == 0)
        return;

    provider->owned_efforts = xcalloc(provider->n_efforts, sizeof(*provider->owned_efforts));
    size_t n_kept = 0;
    for (size_t i = 0; i < provider->n_efforts; i++) {
        /* "none" stays offered: requests express it as thinking off. */
        if (anthropic_effort_expressible(provider->efforts[i]) ||
            strcmp(provider->efforts[i], "none") == 0)
            provider->owned_efforts[n_kept++] = provider->efforts[i];
    }
    provider->efforts = provider->owned_efforts;
    provider->n_efforts = n_kept;
}

/* The def's extra_headers object as "Name: value" templates, or NULL. A malformed literal is a
 * programming error worth a warning, not a construction failure. */
static char **def_extra_headers(const struct provider_def *def)
{
    if (!def->extra_headers)
        return NULL;
    json_t *object = json_loads(def->extra_headers, 0, NULL);
    if (!object) {
        hax_warn("provider '%s': default extra_headers is not valid JSON — ignoring it", def->id);
        return NULL;
    }
    char *label = xasprintf("provider '%s' default extra_headers", def->id);
    char **headers = provider_headers_from_object(object, label);
    free(label);
    json_decref(object);
    return headers;
}

static const char *resolve_display_name(const struct provider_def *def, const char *prefix)
{
    const char *configured = config_scoped_str(prefix, "display_name");
    if (configured && *configured)
        return configured;
    return def->display_name ? def->display_name : def->id;
}

struct provider *http_provider_new(const struct provider_def *def)
{
    const char *name = def->id;
    char *prefix = xasprintf("providers.%s", name);
    const char *api = NULL;
    const struct wire *wire = resolve_wire(def, prefix, &api);
    if (!wire) {
        free(prefix);
        return NULL;
    }
    enum http_metadata_api metadata_api = resolve_metadata_api(def, wire, prefix);
    /* model_apis or api "catalog" declares a mixed-protocol gateway: catalog hints route models,
     * and every dialect's fields are live for the warn pass below. */
    int routes_wires = !def->require_model_route &&
                       (strcasecmp(api, "catalog") == 0 || wire_rules_declared(prefix));

    /* The Anthropic metadata dialect consumes `version` for its /models headers even when no
     * request wire would. */
    static const char *const METADATA_FIELDS[] = {"version", NULL};
    /* A pinned def's api is fixed (resolve_wire warns when config sets it); an unpinned def's
     * wire already reflects config. Key fields are consumed only when a static key
     * authenticates the provider; the port only when the def's base_url is port-templated. */
    unsigned classes = wire == &WIRE_ANTHROPIC_MESSAGES ? PROVIDER_FIELD_ANTHROPIC
                       : wire == &WIRE_OPENAI_RESPONSES ? PROVIDER_FIELD_OPENAI_RESPONSES
                                                        : PROVIDER_FIELD_OPENAI_CHAT;
    if (routes_wires || def->require_model_route)
        classes |= PROVIDER_FIELD_OPENAI | PROVIDER_FIELD_ANTHROPIC;
    if (!def->auth_source)
        classes |= PROVIDER_FIELD_KEYED | (def->pinned ? 0 : PROVIDER_FIELD_UNPINNED);
    if (def_base_url_port_templated(def))
        classes |= PROVIDER_FIELD_PORT_TEMPLATED;
    provider_warn_unused_fields(name, wire->id, classes,
                                metadata_api == HTTP_METADATA_ANTHROPIC ? METADATA_FIELDS : NULL);

    const char *configured_base = config_scoped_str(prefix, "base_url");
    /* Silently accepting the key would fake a redirect the pin just refused. */
    if (def->pinned && configured_base && *configured_base) {
        if (def->resolve_account_url)
            hax_warn("provider '%s': base_url comes from your account and cannot be changed", name);
        else
            hax_warn("provider '%s': base_url is pinned to %s — use a custom provider for "
                     "another endpoint",
                     name, def->base_url);
    }
    char *base_url = def_base_url(def);
    if (!base_url) {
        char *key = xasprintf("%s.base_url", prefix);
        const struct config_setting *setting = config_setting_find(key);
        if (setting && setting->env_var)
            hax_err("provider '%s': no base_url (set %s, or %s in config.json)", name,
                    setting->env_var, key);
        else
            hax_err("provider '%s': no base_url (set %s in config.json)", name, key);
        free(key);
        free(prefix);
        return NULL;
    }

    int model_discovered = 0;
    if (def->discover && def->discover(base_url, &model_discovered) != 0) {
        free(base_url);
        free(prefix);
        return NULL;
    }

    /* Credentials must exist before anything else is built: a logged-out provider fails
     * construction with the hook's diagnostics, like a missing base_url. */
    struct http_auth_source auth = {0};
    if (def->auth_source && def->auth_source(def, &auth) != 0) {
        free(base_url);
        free(prefix);
        return NULL;
    }

    const char *api_key = NULL;
    if (!auth.ops) {
        const char *api_key_env =
            def->pinned ? def->api_key_env : config_scoped_str(prefix, "api_key_env");
        if (!def->pinned && (!api_key_env || !*api_key_env))
            api_key_env = def->api_key_env;
        api_key = provider_api_key(prefix, api_key_env);
    }
    if (def->resolve_account_url) {
        free(base_url);
        if (!api_key)
            hax_err("provider '%s': set %s before connecting", name, def->api_key_env);
        base_url = api_key ? def->resolve_account_url(api_key) : NULL;
        if (!base_url) {
            if (auth.ops)
                auth.ops->destroy(auth.state);
            free(prefix);
            return NULL;
        }
    }

    struct http_provider *provider = xcalloc(1, sizeof(*provider));
    provider->base_url = base_url;
    provider->config_prefix = prefix;
    provider->auth = auth;
    provider->api_key = api_key ? xstrdup(api_key) : NULL;
    provider->bearer_auth = def->bearer_auth;
    provider->require_model_route = def->require_model_route;
    provider->name = xstrdup(resolve_display_name(def, prefix));
    const char *catalog_id = provider_catalog_id(def);
    provider->catalog_id = catalog_id ? xstrdup(catalog_id) : NULL;
    provider->wire = wire;
    provider->endpoint = xasprintf("%s%s", provider->base_url, provider->wire->path);
    /* On the OpenAI side any OpenAI-family wire carries the same Bearer scheme; only a Messages
     * default wire paired with OpenAI-shaped metadata needs the explicit Chat stand-in. */
    if (metadata_api == HTTP_METADATA_ANTHROPIC)
        provider->metadata_wire = &WIRE_ANTHROPIC_MESSAGES;
    else if (provider->wire == &WIRE_ANTHROPIC_MESSAGES)
        provider->metadata_wire = &WIRE_OPENAI_CHAT;
    else
        provider->metadata_wire = provider->wire;
    resolve_wire_rules(provider, prefix);
    provider->catalog_wires = routes_wires;
    /* Catalog routing with no rules, no catalog identity, and no configured api hint would
     * silently send every model to the default wire. */
    if (provider->catalog_wires && !provider->catalog_id && provider->n_wire_rules == 0 &&
        !catalog_config_routes_models(name))
        hax_warn("provider '%s': models route by catalog metadata, but catalog_id is not set",
                 provider->name);
    /* Resolved regardless of the default wire: per-model rules can route to Messages. */
    const char *version = config_scoped_str(prefix, "version");
    provider->version = xstrdup(version && *version ? version : MESSAGES_DEFAULT_VERSION);

    provider->send_cache_key = config_scoped_bool_or(prefix, "send_cache_key", def->send_cache_key);
    provider->system_message = responses_system_message_parse(
        config_scoped_str(prefix, "system_message"),
        responses_system_message_parse(def->system_message, RESPONSES_SYSTEM_INSTRUCTIONS));
    provider->request_cost = config_scoped_bool_or(prefix, "request_cost", def->request_cost);
    provider->cache_mode = resolve_cache_mode(prefix, def->cache);
    provider->cache_ttl = xstrdup(provider_cache_ttl(prefix));
    resolve_configured_reasoning_replay(provider, prefix, def->reasoning_roundtrip);
    provider->reasoning_required = resolve_reasoning_requirement(prefix, def->reasoning_required);
    warn_unmet_reasoning_requirement(provider, name);
    provider->reasoning_format = chat_reasoning_format_parse(
        config_scoped_str(prefix, "reasoning_format"),
        chat_reasoning_format_parse(def->reasoning_format, CHAT_REASONING_FLAT));
    thinking_setting_parse(def->thinking_mode, &provider->thinking);
    provider->strict_signatures = def->strict_signatures;
    /* The user's headers replace same-named def defaults, as extra_body members do. */
    char **def_headers = def_extra_headers(def);
    char **config_headers = provider_extra_header_templates(prefix);
    provider->extra_headers = provider_headers_merge(def_headers, config_headers);
    string_array_free(config_headers);
    string_array_free(def_headers);
    provider->extra_body = provider_extra_body(prefix);
    if (def->extra_body) {
        /* The user's members merge over the def's, so config can override endpoint defaults. */
        json_t *merged = json_loads(def->extra_body, 0, NULL);
        if (merged) {
            if (provider->extra_body)
                json_object_update_recursive(merged, provider->extra_body);
            json_decref(provider->extra_body);
            provider->extra_body = merged;
        }
    }
    provider->overflow_phrases = provider_overflow_phrases(prefix);

    provider->length_hint = def->length_hint;
    /* Efforts are advisory offers narrowed by per-model metadata, so they default on; defs opt
     * out backends with no categorical effort. */
    if (!def->no_efforts) {
        provider->efforts = EFFORT_LADDER;
        provider->n_efforts = EFFORT_LADDER_N;
    }
    narrow_messages_efforts(provider);
    provider->parse_model = def->parse_model;

    if (def->load_defaults)
        def->load_defaults(&provider->default_model, &provider->default_effort);
    provider->base.default_model = provider->default_model;
    provider->base.default_effort = provider->default_effort;

    provider->base.id = name;
    provider->base.model_discovered = model_discovered;
    provider->base.name = provider->name;
    provider->base.catalog_id = provider->catalog_id;
    provider->base.stream = http_provider_stream;
    if (metadata_api == HTTP_METADATA_ANTHROPIC) {
        provider->base.list_models = anthropic_list_models;
        provider->base.probe_model = anthropic_probe_model;
    } else {
        provider->base.list_models = openai_list_models;
        provider->base.probe_model = openai_probe_model;
    }
    /* Like parse_model (which only the def's own listing consults), the probe and listing hooks
     * refine the def's metadata dialect: a configured metadata_api that moves the provider to
     * another dialect must keep that dialect's requests, not a mixed pairing. */
    if (metadata_api == def_metadata_api(def, wire)) {
        if (def->probe_model)
            provider->base.probe_model = def->probe_model;
        if (def->list_models)
            provider->base.list_models = def->list_models;
    }
    if (def->query_usage)
        provider->base.query_usage = def->query_usage;
    if (def->model_label)
        provider->base.model_label = def->model_label;
    provider->base.list_efforts = http_provider_list_efforts;
    provider->base.destroy = http_provider_destroy;
    return &provider->base;
}
