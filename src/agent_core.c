/* SPDX-License-Identifier: MIT */
#include "agent_core.h"

#include <stdlib.h>
#include <string.h>

#include "agent_env.h"
#include "agent_stream.h"
#include "agent_usage.h"
#include "buf.h"
#include "config.h"
#include "diag.h"
#include "effort.h"
#include "item.h"
#include "model_meta.h"
#include "provider.h"
#include "session.h"
#include "tool.h"
#include "transcript.h"
#include "turn.h"
#include "xalloc.h"
#include "providers/registry.h"
#include "terminal/interrupt.h"
#include "tools/bash_env.h"
#include "tools/task_registry.h"

/* Dynamic environment and project guidance are appended by build_system_prompt. */
static const char DEFAULT_SYSTEM_PROMPT[] =
    "You are hax, a minimalist coding assistant running in the user's terminal.\n"
    "\n"
    "Prefer action over explanation: when a question can be answered by running a command or "
    "reading a file, do so. Be concise: no filler, no trailing summaries. Reference code as "
    "path:line. Before substantial work, say in one sentence what you're about to do; while "
    "working, mention only meaningful developments (a root cause, a change of direction, a blocker "
    "worth a decision), not routine steps.\n"
    "\n"
    "When something is ambiguous, infer from the code and pick a sensible default rather than "
    "stopping. Ask only when genuinely blocked: the choice materially changes the result, an "
    "action is destructive or affects shared state, or you need a value you can't obtain. To ask, "
    "end your turn with one targeted question and a recommended default.\n"
    "\n"
    "Prefer read/edit/write for ordinary file operations. Run unrelated commands as separate tool "
    "calls, several per response when independent, rather than joining them with `;`, `&&`, or "
    "`echo` separators: the user sees each call on its own, which keeps your work easy to follow "
    "and steer. Bash remains useful for searches, pipelines, formatters, and bulk "
    "transformations.\n"
    "\n"
    "Keep changes focused on the request and consistent with the surrounding code. Avoid "
    "abstractions the change doesn't need. Use clear names and structure to show what the code "
    "does; use comments for rationale or constraints a reader couldn't otherwise infer.\n"
    "\n"
    "Preserve the user's existing work. Don't commit, change branches, rewrite history, or push "
    "unless asked.\n"
    "\n"
    "In reviews, lead with findings, most important first, without recapping or praising the "
    "change. Put minor points last. If you found no issues, say so briefly.";

static const struct tool *const TOOLS[] = {
    &TOOL_READ, &TOOL_EDIT, &TOOL_WRITE, &TOOL_BASH, &TOOL_TASK_WAIT,
};
#define N_TOOLS (sizeof(TOOLS) / sizeof(TOOLS[0]))

static const struct tool *const *active_tools = TOOLS;
static size_t n_active_tools = N_TOOLS;

void agent_set_tools(const struct tool *const *table, size_t count)
{
    active_tools = table ? table : TOOLS;
    n_active_tools = table ? count : N_TOOLS;
}

const struct tool *agent_find_tool(const char *name)
{
    for (size_t i = 0; i < n_active_tools; i++) {
        if (strcmp(active_tools[i]->def.name, name) == 0)
            return active_tools[i];
    }
    return NULL;
}

void agent_session_append(struct agent_session *session, struct item item)
{
    if (session->n_items == session->cap_items) {
        size_t capacity = session->cap_items ? session->cap_items * 2 : 16;
        session->items = xrealloc(session->items, capacity * sizeof(*session->items));
        session->cap_items = capacity;
    }
    session->items[session->n_items++] = item;
}

static char *resolve_effort(const struct provider *provider, const char *model)
{
    struct effort_set levels;
    model_meta_efforts(provider, model, &levels);
    if (levels.count == 0)
        return NULL;

    /* Provider defaults can also name a level that the selected model rejects. */
    const char *default_effort = provider ? provider->default_effort : NULL;
    if (default_effort && *default_effort && !effort_set_has(&levels, default_effort))
        default_effort = effort_clamp(&levels, default_effort);

    const char *requested = config_str("effort");
    if (!requested)
        return (default_effort && *default_effort) ? xstrdup(default_effort) : NULL;
    if (!*requested)
        return NULL;
    if (effort_set_has(&levels, requested))
        return xstrdup(requested);

    /* A setting carried across models is clamped instead of sent as an invalid level. */
    const char *clamped = effort_clamp(&levels, requested);
    if (clamped)
        return xstrdup(clamped);
    return (default_effort && *default_effort) ? xstrdup(default_effort) : NULL;
}

/* Expand a configured prompt value, falling back so the session still comes up when an @file
 * has gone missing. NULL `value` selects `fallback`; NULL `fallback` means skip on failure. */
static char *resolve_prompt(const char *value, const char *fallback)
{
    if (!value)
        value = fallback;
    if (!value)
        return NULL;

    char *error = NULL;
    char *text = config_prompt_expand(value, &error);
    if (!text) {
        hax_warn("%s — %s", error ? error : "couldn't expand prompt value",
                 fallback ? "using the built-in prompt" : "skipping");
        free(error);
        return fallback ? xstrdup(fallback) : NULL;
    }
    return text;
}

static void append_prompt_part(struct buf *b, const char *part)
{
    if (!part || !*part)
        return;
    if (b->len > 0)
        buf_append_str(b, "\n\n");
    buf_append_str(b, part);
}

static char *build_system_prompt(const char *model_label, int raw)
{
    if (raw)
        return NULL;

    /* "(none)" opts out of the system message entirely; "" empties only the base prompt. */
    const char *base_value = config_str("system_prompt");
    if (base_value && strcmp(base_value, "(none)") == 0)
        return NULL;

    char *base = resolve_prompt(base_value, DEFAULT_SYSTEM_PROMPT);
    char *append = resolve_prompt(config_str("system_prompt_append"), NULL);
    char *suffix = agent_env_build_suffix(model_label);

    struct buf b;
    buf_init(&b);
    append_prompt_part(&b, base);
    append_prompt_part(&b, append);
    append_prompt_part(&b, suffix);
    free(base);
    free(append);
    free(suffix);

    if (b.len == 0) {
        buf_free(&b);
        return NULL;
    }
    return buf_steal(&b);
}

static char *resolve_model_label(struct provider *provider, const char *model)
{
    if (!model)
        return NULL;
    return (provider && provider->model_label) ? provider->model_label(provider, model)
                                               : xstrdup(model);
}

/* The configured model, else the provider's default; NULL when neither names one. */
static char *selected_model(const struct provider *provider)
{
    const char *model = config_str("model");
    if ((!model || !*model) && provider)
        model = provider->default_model;
    return (model && *model) ? xstrdup(model) : NULL;
}

const char *agent_provider_id(const struct provider *provider)
{
    const char *id = config_str("provider");
    if (id && *id)
        return provider_canonical_id(id);
    return provider ? provider_stable_id(provider) : NULL;
}

const char *agent_provider_log_name(const struct provider *provider)
{
    const char *id = agent_provider_id(provider);
    return (id && *id) ? id : "none";
}

int agent_recording_enabled(const struct provider *provider)
{
    const char *id = agent_provider_id(provider);
    const struct provider_def *def = id ? provider_find(id) : NULL;
    return !config_bool_or("no_session", def && def->internal);
}

/* Keep subprocess inheritance synchronized at every settings-resolution point. */
static void export_selection(const struct provider *provider, const struct agent_session *session)
{
    bash_env_set_selection(agent_provider_id(provider), session->model, session->effort);
}

void agent_session_init(struct agent_session *session, struct provider *provider,
                        const struct hax_opts *opts)
{
    memset(session, 0, sizeof(*session));
    session->last_user_turn_ms = -1;

    session->model = selected_model(provider);
    session->model_label = resolve_model_label(provider, session->model);
    session->provider_id = provider ? provider_stable_id(provider) : NULL;

    /* An empty system prompt suppresses only that message; raw mode also suppresses tools. */
    session->raw_mode = opts->raw;
    session->system_prompt = build_system_prompt(session->model_label, opts->raw);
    session->effort = resolve_effort(provider, session->model);

    if (!opts->raw) {
        session->tools = xmalloc(n_active_tools * sizeof(*session->tools));
        for (size_t i = 0; i < n_active_tools; i++) {
            const struct tool_def *def =
                active_tools[i]->advertise ? active_tools[i]->advertise() : &active_tools[i]->def;
            if (def)
                session->tools[session->n_tools++] = *def;
        }
    }
    export_selection(provider, session);
}

void agent_session_reconfigure(struct agent_session *session, struct provider *provider)
{
    char *new_model = selected_model(provider);
    char *new_model_label = resolve_model_label(provider, new_model);
    free(session->model);
    free(session->model_label);
    session->model = new_model;
    session->model_label = new_model_label;
    session->provider_id = provider_stable_id(provider);
    /* The Environment section embeds the selected model. */
    free(session->system_prompt);
    session->system_prompt = build_system_prompt(session->model_label, session->raw_mode);
    char *effort = resolve_effort(provider, session->model);
    free(session->effort);
    session->effort = effort;
    session->compact_failures = 0;
    export_selection(provider, session);
}

int agent_session_resync_effort(struct agent_session *session, struct provider *provider,
                                char **previous)
{
    if (previous)
        *previous = NULL;
    if (!session || !provider || !session->model || !*session->model)
        return 0;
    /* Bounded: this runs on the interactive foreground thread, and a router-autoload probe can
     * take minutes. A late report refines effort before the next prompt instead. */
    model_meta_wait_ms(provider, MODEL_META_WAIT_MS, NULL, NULL);
    char *effort = resolve_effort(provider, session->model);
    int unchanged = (!effort && !session->effort) ||
                    (effort && session->effort && strcmp(effort, session->effort) == 0);
    if (unchanged) {
        free(effort);
        return 0;
    }
    if (previous)
        *previous = session->effort;
    else
        free(session->effort);
    session->effort = effort;
    export_selection(provider, session);
    return 1;
}

void agent_session_free(struct agent_session *session)
{
    for (size_t i = 0; i < session->n_items; i++)
        item_free(&session->items[i]);
    free(session->items);
    for (size_t i = 0; i < session->n_retired; i++)
        item_free(&session->retired[i]);
    free(session->retired);
    free(session->tools);
    free(session->system_prompt);
    free(session->model);
    free(session->model_label);
    free(session->effort);
    memset(session, 0, sizeof(*session));
}

void agent_session_reset(struct agent_session *session)
{
    for (size_t i = 0; i < session->n_items; i++)
        item_free(&session->items[i]);
    session->n_items = 0;
    for (size_t i = 0; i < session->n_retired; i++)
        item_free(&session->retired[i]);
    session->n_retired = 0;
    session->worked_ms = 0;
    session->last_user_turn_ms = -1;
    session->compact_failures = 0;
}

void agent_session_retire(struct agent_session *session, size_t from)
{
    if (from >= session->n_items)
        return;
    size_t count = session->n_items - from;
    if (session->n_retired + count > session->cap_retired) {
        session->cap_retired = session->n_retired + count;
        session->retired =
            xrealloc(session->retired, session->cap_retired * sizeof(*session->retired));
    }
    memcpy(session->retired + session->n_retired, session->items + from,
           count * sizeof(*session->items));
    session->n_retired += count;
    session->n_items = from;
    /* The newest completed turn is gone; its duration must not describe the kept tail. */
    session->last_user_turn_ms = -1;
}

void agent_session_adopt(struct agent_session *session, struct session_loaded *loaded)
{
    agent_session_reset(session);
    free(session->items);
    free(session->retired);
    session->items = loaded->items;
    session->n_items = loaded->n_items;
    session->cap_items = loaded->n_items;
    session->retired = loaded->retired;
    session->n_retired = loaded->n_retired;
    session->cap_retired = loaded->n_retired;
    session->worked_ms = loaded->worked_ms;
    session->last_user_turn_ms = loaded->last_user_turn_ms;
    loaded->items = NULL;
    loaded->n_items = 0;
    loaded->retired = NULL;
    loaded->n_retired = 0;
}

void agent_session_add_worked(struct agent_session *session, long elapsed_ms)
{
    if (elapsed_ms < 0)
        return;
    session->worked_ms += elapsed_ms;
    session->last_user_turn_ms = elapsed_ms;
}

struct context agent_session_context(const struct agent_session *session)
{
    /* Derived, not tracked: /undo, /fork, and a resumed file all land on the right answer with no
     * cached index to keep honest. */
    size_t floor = items_context_floor(session->items, session->n_items);
    /* Ctrl-T reaches an untouched session, and offsetting a null pointer is undefined even by
     * zero. */
    struct item *items = session->items ? session->items + floor : NULL;
    return (struct context){
        .system_prompt = session->system_prompt,
        .items = items,
        .n_items = session->n_items - floor,
        .tools = session->tools,
        .n_tools = session->n_tools,
        .effort = session->effort,
        /* Unknown by default (adapters treat it as yes); callers that
         * know the provider overwrite with model_meta_image_input(). */
        .image_input = -1,
    };
}

void agent_session_add_user(struct agent_session *session, const char *text)
{
    agent_session_append(session, (struct item){.kind = ITEM_TURN_BOUNDARY});
    agent_session_append(session, (struct item){.kind = ITEM_USER_MESSAGE, .text = xstrdup(text)});
}

void agent_session_add_continuation(struct agent_session *session)
{
    agent_session_append(session, (struct item){.kind = ITEM_TURN_BOUNDARY});
    agent_session_append(session, (struct item){
                                      .kind = ITEM_USER_MESSAGE,
                                      .text = xstrdup(CONTINUE_MARKER),
                                      .origin = ITEM_ORIGIN_CONTINUATION,
                                  });
}

void agent_session_add_boundary(struct agent_session *session)
{
    agent_session_append(session, (struct item){.kind = ITEM_TURN_BOUNDARY});
}

void agent_session_mark_interrupt(struct agent_session *session)
{
    /* Look past inert trailing items (usage records, boundaries) to the
     * last *content* item — a usage record between the tool batch and
     * this check must not hide an already-marked result and provoke a
     * duplicate marker. */
    size_t i = session->n_items;
    while (i > 0 && (session->items[i - 1].kind == ITEM_TURN_USAGE ||
                     session->items[i - 1].kind == ITEM_TURN_BOUNDARY))
        i--;
    /* A tail already carrying interrupt provenance — a killed tool's result or a skipped
     * call — reads as interrupted without a second marker. */
    if (i > 0 && (session->items[i - 1].origin == ITEM_ORIGIN_INTERRUPTED ||
                  session->items[i - 1].origin == ITEM_ORIGIN_SKIPPED))
        return;
    agent_session_append(session, (struct item){
                                      .kind = ITEM_ASSISTANT_MESSAGE,
                                      .text = xstrdup(INTERRUPT_MARKER),
                                      .origin = ITEM_ORIGIN_INTERRUPTED,
                                  });
}

enum agent_resume_tail agent_session_resume_tail(const struct agent_session *session)
{
    for (size_t i = session->n_items; i-- > 0;) {
        const struct item *item = &session->items[i];
        if (item->kind == ITEM_TURN_USAGE || item->kind == ITEM_TURN_BOUNDARY)
            continue;
        if (item->origin == ITEM_ORIGIN_INTERRUPTED || item->origin == ITEM_ORIGIN_SKIPPED)
            return AGENT_RESUME_TAIL_MARKED;
        /* A compaction seed is synthetic: the response it awaits is a fresh turn, not an
         * answer to recorded user input. */
        if (item->kind == ITEM_USER_MESSAGE && item->origin != ITEM_ORIGIN_COMPACT_SEED)
            return AGENT_RESUME_TAIL_USER;
        return AGENT_RESUME_TAIL_CLEAN;
    }
    return AGENT_RESUME_TAIL_EMPTY;
}

/* Window use the newest usage record in `window` reports, or -1 when none does. `at`, when
 * non-NULL, receives the record's index. */
static long last_context_tokens(const struct context *window, size_t *at)
{
    /* A summarization request reports the window it summarized, not the conversation's: reading
     * it after a successful compaction would immediately recompact the seed, and after a failed
     * one it would stand in for the last agent turn. Usage records written before origins were
     * stamped are recognized by position, right after the seed. */
    size_t floor = 0;
    if (window->n_items > 0 && window->items[0].origin == ITEM_ORIGIN_COMPACT_SEED) {
        floor = 1;
        while (floor < window->n_items && window->items[floor].kind == ITEM_TURN_USAGE)
            floor++;
    }
    for (size_t i = window->n_items; i-- > floor;) {
        const struct item *item = &window->items[i];
        if (item->kind != ITEM_TURN_USAGE || !item->usage || item->origin == ITEM_ORIGIN_COMPACTION)
            continue;
        const struct stream_usage *usage = &item->usage->usage;
        if (usage->input_tokens >= 0 && usage->output_tokens >= 0) {
            if (at)
                *at = i;
            return usage->input_tokens + usage->output_tokens;
        }
    }
    return -1;
}

long agent_session_last_context_tokens(const struct agent_session *session)
{
    struct context window = agent_session_context(session);
    return last_context_tokens(&window, NULL);
}

int agent_user_turn_item_index(const struct agent_session *session, size_t turn_index,
                               size_t *item_index_out)
{
    size_t turns_seen = 0;
    for (size_t i = 0; i < session->n_items; i++) {
        if (item_is_typed_prompt(&session->items[i])) {
            if (turns_seen == turn_index) {
                *item_index_out = i;
                return 0;
            }
            turns_seen++;
        }
    }
    return -1;
}

size_t agent_user_turn_count(const struct agent_session *session)
{
    size_t count = 0;
    for (size_t i = 0; i < session->n_items; i++)
        if (item_is_typed_prompt(&session->items[i]))
            count++;
    return count;
}

const char *agent_user_turn_text(const struct agent_session *session, size_t turn_index)
{
    size_t item_index;
    if (agent_user_turn_item_index(session, turn_index, &item_index) != 0)
        return NULL;
    return session->items[item_index].text;
}

const char *agent_session_last_response(const struct agent_session *session, size_t from)
{
    for (size_t i = session->n_items; i > from; i--) {
        const struct item *item = &session->items[i - 1];
        if (item->kind == ITEM_ASSISTANT_MESSAGE && item->text && item->text[0])
            return item->text;
    }
    return NULL;
}

long agent_session_context_estimate(const struct agent_session *session)
{
    struct context window = agent_session_context(session);
    size_t at;
    long tokens = last_context_tokens(&window, &at);
    if (tokens < 0)
        return -1;

    /* A turn's usage record follows the tool results that answer its response, so results
     * between the turn's boundary and the record were not part of the request it measures. */
    size_t turn_start = at;
    while (turn_start > 0 && window.items[turn_start - 1].kind != ITEM_TURN_BOUNDARY)
        turn_start--;
    for (size_t i = turn_start; i < at; i++)
        if (window.items[i].kind == ITEM_TOOL_RESULT)
            tokens += items_token_estimate(&window.items[i], 1);
    return tokens + items_token_estimate(window.items + at + 1, window.n_items - at - 1);
}

static int usage_reports_tokens(const struct item *item)
{
    if (item->kind != ITEM_TURN_USAGE || !item->usage)
        return 0;
    const struct stream_usage *usage = &item->usage->usage;
    return usage->input_tokens >= 0 || usage->output_tokens >= 0;
}

int agent_session_has_reported_usage(const struct agent_session *session)
{
    for (size_t i = 0; i < session->n_items; i++) {
        if (usage_reports_tokens(&session->items[i]))
            return 1;
    }
    /* A retired inherited usage record is neither this session's context nor its bill. */
    for (size_t i = 0; i < session->n_retired; i++) {
        if (!session->retired[i].inherited && usage_reports_tokens(&session->retired[i]))
            return 1;
    }
    return 0;
}

/* The live path reads the context limit and rates only after the pre-request wait has let the
 * model probe land; a resumed record reads them before any request. Without reported tokens
 * nothing consults metadata, so there is nothing to wait for. */
static void settle_resumed_metadata(struct provider *provider, const struct agent_session *session)
{
    if (provider && agent_session_has_reported_usage(session))
        model_meta_wait_ms(provider, MODEL_META_WAIT_MS, NULL, NULL);
}

void agent_session_prepare_resumed(struct agent_session *session, struct provider *provider,
                                   const char *path, const struct session_meta *recorded,
                                   struct transcript_log *transcript, struct agent_resumed *out)
{
    memset(out, 0, sizeof(*out));
    if (agent_recording_enabled(provider))
        out->session_log = session_log_resume(path, recorded->provider, recorded->model,
                                              recorded->effort, recorded->preset, session->n_items);
    /* Staged until the next append, so an unused override leaves the file as recorded. */
    session_log_set_meta(out->session_log, agent_provider_log_name(provider), session->model,
                         session->model_label, session->effort, config_str("preset"));
    transcript_log_append(transcript, session->items, session->n_items);

    settle_resumed_metadata(provider, session);
    out->tail = agent_session_resume_tail(session);
}

/* An ordinary session then stores nothing extra, while a renamed provider or a gguf path still
 * reads as the banner showed it. */
static char *label_if_distinct(const char *label, const char *wire_id)
{
    if (!label || !*label || (wire_id && strcmp(label, wire_id) == 0))
        return NULL;
    return xstrdup(label);
}

static void fill_provenance(struct turn_provenance *provenance, struct agent_session *session,
                            const struct provider *provider, const struct stream_response *response)
{
    provenance->provider_label =
        label_if_distinct(provider ? provider->name : NULL, session->provider_id);
    provenance->model_label = label_if_distinct(session->model_label, session->model);
    provenance->effort = session->effort && *session->effort ? xstrdup(session->effort) : NULL;
    if (!response)
        return;

    provenance->served_model = label_if_distinct(response->model, session->model);
    provenance->route = response->route ? xstrdup(response->route) : NULL;
    provenance->response_id = response->id ? xstrdup(response->id) : NULL;
}

void agent_session_add_turn_usage(struct agent_session *session, const struct provider *provider,
                                  const struct stream_usage *usage, long elapsed_ms,
                                  long first_token_offset_ms,
                                  const struct stream_response *response, enum item_origin origin)
{
    struct turn_usage *turn_usage =
        agent_turn_usage_new(usage, elapsed_ms, first_token_offset_ms, provider, session->model);
    if (!turn_usage)
        return;
    fill_provenance(&turn_usage->provenance, session, provider, response);
    agent_session_append(
        session, (struct item){
                     .kind = ITEM_TURN_USAGE,
                     .usage = turn_usage,
                     .origin = origin,
                     .provider = session->provider_id ? xstrdup(session->provider_id) : NULL,
                     .model = session->model && *session->model ? xstrdup(session->model) : NULL,
                 });
}

struct agent_absorb_result agent_session_absorb(struct agent_session *session, struct turn *turn)
{
    struct agent_absorb_result result = {.items_from = session->n_items};
    size_t count = 0;
    struct item *items = turn_take_items(turn, &count);

    for (size_t i = 0; i < count; i++) {
        if (items[i].kind == ITEM_TOOL_CALL)
            result.had_tool_call = 1;
        /* Reasoning can be model-bound. Display identity also distinguishes custom endpoints
         * that share one constructor. */
        if (items[i].kind == ITEM_REASONING) {
            items[i].provider = session->provider_id ? xstrdup(session->provider_id) : NULL;
            items[i].model = session->model ? xstrdup(session->model) : NULL;
        }
        agent_session_append(session, items[i]);
    }
    free(items);
    return result;
}

void agent_session_add_attempt_usage(struct agent_session *session, const struct provider *provider,
                                     const struct attempt *attempt, enum item_origin origin)
{
    struct stream_response response = {
        .id = attempt->response_id,
        .model = attempt->served_model,
        .route = attempt->route,
    };
    agent_session_add_turn_usage(session, provider, &attempt->usage, attempt->elapsed_ms,
                                 attempt->first_token_offset_ms, &response, origin);
}

void agent_flush_logs(struct transcript_log *tlog, struct session_log *slog,
                      const struct item *items, size_t n_items)
{
    transcript_log_append(tlog, items, n_items);
    session_log_append(slog, items, n_items);
}

void agent_finalize_tasks(struct agent_session *session, struct transcript_log *tlog,
                          struct session_log *slog)
{
    /* Record the terminal state before the shutdown destroys uncollected output. */
    char *exit_note = task_exit_note();
    if (exit_note)
        agent_session_append(session, (struct item){
                                          .kind = ITEM_USER_MESSAGE,
                                          .text = exit_note,
                                          .origin = ITEM_ORIGIN_TASK_NOTE,
                                      });
    /* The note is bookkeeping, not a turn: it must not commit a staged selection (such as a
     * `/new <preset>` meant for the next conversation) into the record being left. */
    session_log_discard_selection(slog);
    agent_flush_logs(tlog, slog, session->items, session->n_items);
    task_registry_shutdown();
}

enum agent_signal agent_interrupt_signal(void)
{
    /* An abort latches a pause too, so read it first. */
    if (interrupt_abort_requested())
        return AGENT_SIGNAL_ABORT;
    if (interrupt_pause_requested())
        return AGENT_SIGNAL_PAUSE;
    return AGENT_SIGNAL_NONE;
}
