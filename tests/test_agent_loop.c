/* SPDX-License-Identifier: MIT */
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "agent_core.h"
#include "agent_loop.h"
#include "agent_stream.h"
#include "agent_tool.h"
#include "compact.h"
#include "config.h"
#include "harness.h"
#include "item.h"
#include "provider.h"
#include "session.h"
#include "tool.h"
#include "turn.h"
#include "xalloc.h"
#include "tools/task_registry.h"
#include "transport/api_error.h"
#include "transport/http.h"

enum script_mode {
    SCRIPT_COMPLETE,
    SCRIPT_PARTIAL_ERROR,
    SCRIPT_PRESTREAM_ERROR,
    SCRIPT_TOOL_ERROR,
    SCRIPT_REASONING_ERROR,
    SCRIPT_RETRY_THEN_COMPLETE,
    /* Cancelled streams end without a terminal event. */
    SCRIPT_REASONING_CANCELLED,
    SCRIPT_REASONING_TEXT_CANCELLED,
    SCRIPT_SEALED_REASONING_TOOL_CANCELLED,
};

static enum script_mode script;

static struct stream_usage usage_tokens(long input, long output)
{
    return (struct stream_usage){
        .input_tokens = input,
        .output_tokens = output,
        .cached_tokens = -1,
        .cache_write_tokens = -1,
        .cache_write_1h_tokens = -1,
        .cost = -1,
    };
}

static void emit_text(stream_cb cb, void *user, const char *text)
{
    struct stream_event ev = {.kind = EV_TEXT_DELTA, .u.text_delta = {.text = text}};
    cb(&ev, user);
}

static void emit_reasoning(stream_cb cb, void *user, const char *text)
{
    struct stream_event ev = {.kind = EV_REASONING_DELTA, .u.reasoning_delta = {.text = text}};
    cb(&ev, user);
}

static void emit_reasoning_item(stream_cb cb, void *user, const char *json)
{
    struct stream_event ev = {.kind = EV_REASONING_ITEM, .u.reasoning_item = {.json = json}};
    cb(&ev, user);
}

static void emit_retry(stream_cb cb, void *user, const struct stream_usage *usage)
{
    struct stream_event ev = {.kind = EV_RETRY,
                              .u.retry = {.attempt = 1, .max_attempts = 5, .usage = usage}};
    cb(&ev, user);
}

static void emit_done(stream_cb cb, void *user, struct stream_usage usage)
{
    struct stream_event ev = {.kind = EV_DONE, .u.done = {.usage = usage}};
    cb(&ev, user);
}

static void emit_error(stream_cb cb, void *user, const char *message,
                       const struct stream_usage *usage)
{
    struct stream_event ev = {.kind = EV_ERROR, .u.error = {.message = message, .usage = usage}};
    cb(&ev, user);
}

static void emit_tool_call(stream_cb cb, void *user, const char *id)
{
    struct stream_event start = {.kind = EV_TOOL_CALL_START,
                                 .u.tool_call_start = {.id = id, .name = "read"}};
    struct stream_event delta = {.kind = EV_TOOL_CALL_DELTA,
                                 .u.tool_call_delta = {.id = id, .args_delta = "{}"}};
    struct stream_event end = {.kind = EV_TOOL_CALL_END, .u.tool_call_end = {.id = id}};
    cb(&start, user);
    cb(&delta, user);
    cb(&end, user);
}

static int scripted_stream(struct provider *p, const struct context *ctx, const char *model,
                           stream_cb cb, void *user, http_tick_cb tick, void *tick_user)
{
    (void)p;
    (void)model;
    (void)tick;
    (void)tick_user;
    EXPECT(ctx != NULL);

    if (script == SCRIPT_PRESTREAM_ERROR) {
        emit_error(cb, user, "failed before output", NULL);
        return 0;
    }

    if (script == SCRIPT_REASONING_ERROR) {
        emit_reasoning(cb, user, "half a thought");
        emit_error(cb, user, "stream ended before completion", NULL);
        return 0;
    }

    if (script == SCRIPT_REASONING_CANCELLED) {
        emit_reasoning(cb, user, "half a thought");
        return 0;
    }

    if (script == SCRIPT_REASONING_TEXT_CANCELLED) {
        emit_reasoning(cb, user, "finished thought");
        emit_text(cb, user, "partial");
        emit_reasoning(cb, user, "half a thought");
        return 0;
    }

    if (script == SCRIPT_SEALED_REASONING_TOOL_CANCELLED) {
        emit_reasoning_item(cb, user, "{\"type\":\"reasoning\"}");
        emit_tool_call(cb, user, "c1");
        return 0;
    }

    if (script == SCRIPT_RETRY_THEN_COMPLETE) {
        struct stream_usage retry_usage = usage_tokens(40, -1);
        emit_reasoning(cb, user, "doomed attempt");
        emit_retry(cb, user, &retry_usage);
        emit_text(cb, user, "partial");
        emit_done(cb, user, usage_tokens(100, 20));
        return 0;
    }

    emit_text(cb, user, script == SCRIPT_TOOL_ERROR ? "before" : "partial");
    if (script == SCRIPT_TOOL_ERROR)
        emit_tool_call(cb, user, "c1");

    if (script == SCRIPT_COMPLETE) {
        emit_done(cb, user, usage_tokens(100, 20));
    } else {
        struct stream_usage usage = usage_tokens(100, 20);
        emit_error(cb, user, "stream failed", &usage);
    }
    return 0;
}

static void session_init(struct agent_session *session)
{
    memset(session, 0, sizeof(*session));
    session->model = xstrdup("model");
}

static void test_partial_error_is_preserved(void)
{
    struct agent_session session;
    session_init(&session);
    struct provider provider = {.name = "test", .stream = scripted_stream};
    struct agent_stream loop_turn;
    script = SCRIPT_PARTIAL_ERROR;

    agent_loop_turn_run(&loop_turn, &session, &provider, NULL, NULL, NULL, NULL, NULL);
    EXPECT(loop_turn.assembly.state == TURN_FAILED);
    EXPECT_STR_EQ(loop_turn.error_message, "stream failed");
    EXPECT(loop_turn.usage.input_tokens == 100);

    struct agent_abort_outcome out =
        agent_loop_turn_absorb_abort(&session, &loop_turn, AGENT_ABORT_PROVIDER_ERROR);
    /* Partial text is useful resumable state, but must be marked incomplete so
     * the next request does not treat it as a finished answer. */
    EXPECT(out.marker_placed);
    EXPECT(out.items_from == 0 && out.items_to == 1);
    EXPECT(session.n_items == 1);
    EXPECT_STR_EQ(session.items[0].text, "partial\n" INTERRUPT_MARKER);

    agent_stream_destroy(&loop_turn);
    agent_session_free(&session);
}

static void test_prestream_error_adds_no_marker(void)
{
    struct agent_session session;
    session_init(&session);
    struct provider provider = {.name = "test", .stream = scripted_stream};
    struct agent_stream loop_turn;
    script = SCRIPT_PRESTREAM_ERROR;

    agent_loop_turn_run(&loop_turn, &session, &provider, NULL, NULL, NULL, NULL, NULL);
    struct agent_abort_outcome out =
        agent_loop_turn_absorb_abort(&session, &loop_turn, AGENT_ABORT_PROVIDER_ERROR);
    /* A provider failure before any event must not fabricate assistant history;
     * retrying should see only the original prompt. */
    EXPECT(!out.marker_placed);
    EXPECT(session.n_items == 0);

    agent_stream_destroy(&loop_turn);
    agent_session_free(&session);
}

static void test_cancelled_tool_call_gets_result(void)
{
    struct agent_session session;
    session_init(&session);
    struct provider provider = {.name = "test", .stream = scripted_stream};
    struct agent_stream loop_turn;
    script = SCRIPT_TOOL_ERROR;

    agent_loop_turn_run(&loop_turn, &session, &provider, NULL, NULL, NULL, NULL, NULL);
    struct agent_abort_outcome out =
        agent_loop_turn_absorb_abort(&session, &loop_turn, AGENT_ABORT_USER_CANCEL);
    /* A user cancel keeps the whole streamed turn, and providers require
     * call/result pairing on the next request. */
    EXPECT(out.items_from == 0 && out.items_to == 2);
    EXPECT(session.n_items == 3);
    EXPECT(session.items[0].kind == ITEM_ASSISTANT_MESSAGE);
    EXPECT(session.items[1].kind == ITEM_TOOL_CALL);
    EXPECT(session.items[2].kind == ITEM_TOOL_RESULT);
    EXPECT_STR_EQ(session.items[2].call_id, "c1");
    EXPECT_STR_EQ(session.items[2].output, INTERRUPT_MARKER);

    agent_stream_destroy(&loop_turn);
    agent_session_free(&session);
}

static void test_provider_error_drops_tool_call(void)
{
    struct agent_session session;
    session_init(&session);
    struct provider provider = {.name = "test", .stream = scripted_stream};
    struct agent_stream loop_turn;
    script = SCRIPT_TOOL_ERROR;

    agent_loop_turn_run(&loop_turn, &session, &provider, NULL, NULL, NULL, NULL, NULL);
    struct agent_abort_outcome out =
        agent_loop_turn_absorb_abort(&session, &loop_turn, AGENT_ABORT_PROVIDER_ERROR);
    /* The call never ran, so replaying it would need a fabricated result;
     * dropping it lets the retry re-issue the same request. The streamed
     * text stays, marked as cut in place — a standalone marker item would
     * serialize glued onto the text on the chat wire. */
    EXPECT(out.marker_placed);
    EXPECT(session.n_items == 1);
    EXPECT(session.items[0].kind == ITEM_ASSISTANT_MESSAGE);
    EXPECT_STR_EQ(session.items[0].text, "before\n" INTERRUPT_MARKER);
    EXPECT(session.items[0].origin == ITEM_ORIGIN_INTERRUPTED);

    agent_stream_destroy(&loop_turn);
    agent_session_free(&session);
}

static void test_provider_error_drops_reasoning(void)
{
    struct agent_session session;
    session_init(&session);
    struct provider provider = {.name = "test", .stream = scripted_stream};
    struct agent_stream loop_turn;
    script = SCRIPT_REASONING_ERROR;

    agent_loop_turn_run(&loop_turn, &session, &provider, NULL, NULL, NULL, NULL, NULL);
    struct agent_abort_outcome out =
        agent_loop_turn_absorb_abort(&session, &loop_turn, AGENT_ABORT_PROVIDER_ERROR);
    /* Truncated reasoning re-sent as finished state derails models. With no
     * text to keep, history stays untouched and marker-free, so a retry
     * re-issues the identical request. */
    EXPECT(!out.marker_placed);
    EXPECT(session.n_items == 0);

    agent_stream_destroy(&loop_turn);
    agent_session_free(&session);
}

static void test_cancel_of_thinking_only_turn_leaves_no_trace(void)
{
    struct agent_session session;
    session_init(&session);
    struct provider provider = {.name = "test", .stream = scripted_stream};
    struct agent_stream loop_turn;
    script = SCRIPT_REASONING_CANCELLED;

    agent_loop_turn_run(&loop_turn, &session, &provider, NULL, NULL, NULL, NULL, NULL);
    struct agent_abort_outcome out =
        agent_loop_turn_absorb_abort(&session, &loop_turn, AGENT_ABORT_USER_CANCEL);
    /* A cancel that caught only truncated thinking evaporates like the
     * provider-error repair: nothing worth replaying, so no marker either. */
    EXPECT(!out.marker_placed);
    EXPECT(session.n_items == 0);

    agent_stream_destroy(&loop_turn);
    agent_session_free(&session);
}

static void test_cancel_keeps_text_but_drops_reasoning(void)
{
    struct agent_session session;
    session_init(&session);
    struct provider provider = {.name = "test", .stream = scripted_stream};
    struct agent_stream loop_turn;
    script = SCRIPT_REASONING_TEXT_CANCELLED;

    agent_loop_turn_run(&loop_turn, &session, &provider, NULL, NULL, NULL, NULL, NULL);
    struct agent_abort_outcome out =
        agent_loop_turn_absorb_abort(&session, &loop_turn, AGENT_ABORT_USER_CANCEL);
    /* Partial text survives with its marker, and so does thinking the model
     * moved past — a completed turn would keep it too. Only the open trailing
     * thought is truncated, and must not reach history: the chat wire would
     * replay it verbatim. */
    EXPECT(out.marker_placed);
    EXPECT(session.n_items == 2);
    EXPECT(session.items[0].kind == ITEM_REASONING);
    EXPECT_STR_EQ(session.items[0].reasoning_text, "finished thought");
    EXPECT(session.items[1].kind == ITEM_ASSISTANT_MESSAGE);
    EXPECT_STR_EQ(session.items[1].text, "partial\n" INTERRUPT_MARKER);

    agent_stream_destroy(&loop_turn);
    agent_session_free(&session);
}

static void test_cancel_keeps_sealed_reasoning_with_tool_call(void)
{
    struct agent_session session;
    session_init(&session);
    struct provider provider = {.name = "test", .stream = scripted_stream};
    struct agent_stream loop_turn;
    script = SCRIPT_SEALED_REASONING_TOOL_CANCELLED;

    agent_loop_turn_run(&loop_turn, &session, &provider, NULL, NULL, NULL, NULL, NULL);
    struct agent_abort_outcome out =
        agent_loop_turn_absorb_abort(&session, &loop_turn, AGENT_ABORT_USER_CANCEL);
    /* A completed call keeps the turn, and providers require the sealed
     * reasoning item to accompany the replayed call. */
    EXPECT(out.marker_placed);
    EXPECT(session.n_items == 3);
    EXPECT(session.items[0].kind == ITEM_REASONING);
    EXPECT_STR_EQ(session.items[0].reasoning_json, "{\"type\":\"reasoning\"}");
    EXPECT(session.items[1].kind == ITEM_TOOL_CALL);
    EXPECT(session.items[2].kind == ITEM_TOOL_RESULT);
    EXPECT_STR_EQ(session.items[2].output, INTERRUPT_MARKER);

    agent_stream_destroy(&loop_turn);
    agent_session_free(&session);
}

static void test_empty_cancel_leaves_no_trace(void)
{
    struct agent_session session;
    session_init(&session);
    struct agent_stream loop_turn;
    agent_stream_init(&loop_turn);

    struct agent_abort_outcome out =
        agent_loop_turn_absorb_abort(&session, &loop_turn, AGENT_ABORT_USER_CANCEL);
    /* A cancel before any output evaporates like a pre-empting pause: history
     * stays untouched and marker-free, so a resume re-sends the request. */
    EXPECT(!out.marker_placed);
    EXPECT(out.items_from == out.items_to);
    EXPECT(session.n_items == 0);

    agent_stream_destroy(&loop_turn);
    agent_session_free(&session);
}

static int chain_turn;
static int chain_two_tools;

static int chain_stream(struct provider *p, const struct context *ctx, const char *model,
                        stream_cb cb, void *user, http_tick_cb tick, void *tick_user)
{
    (void)p;
    (void)model;
    (void)tick;
    (void)tick_user;
    EXPECT(ctx != NULL);
    chain_turn++;

    if (chain_turn == 1) {
        emit_tool_call(cb, user, "c1");
        if (chain_two_tools)
            emit_tool_call(cb, user, "c2");
    } else {
        emit_text(cb, user, "finished");
    }
    emit_done(cb, user, usage_tokens(10 * chain_turn, 2));
    return 0;
}

static char *captured_session_id;

static int capture_stream(struct provider *p, const struct context *ctx, const char *model,
                          stream_cb cb, void *user, http_tick_cb tick, void *tick_user)
{
    (void)p;
    (void)model;
    (void)tick;
    (void)tick_user;
    free(captured_session_id);
    captured_session_id = ctx->session_id ? xstrdup(ctx->session_id) : NULL;
    emit_text(cb, user, "done");
    emit_done(cb, user, usage_tokens(10, 2));
    return 0;
}

/* The loop hands the session log's conversation id to the provider, and nothing without one. */
static void test_loop_passes_conversation_id_to_provider(void)
{
    setenv("XDG_STATE_HOME", t_tempdir(), 1);
    unsetenv("HAX_NO_SESSION");
    struct session_log *slog = session_log_open("test", "model", NULL, NULL, NULL);
    EXPECT(slog != NULL);

    struct agent_session session;
    session_init(&session);
    agent_session_add_user(&session, "hi");
    struct provider provider = {.name = "test", .stream = capture_stream};
    struct agent_loop_params params = {
        .session = &session, .provider = &provider, .slog = slog, .max_turns = -1};
    struct agent_loop_result result;
    agent_loop_run(&params, &result);
    EXPECT(captured_session_id != NULL && session_log_id(slog) != NULL);
    if (captured_session_id && session_log_id(slog))
        EXPECT_STR_EQ(captured_session_id, session_log_id(slog));
    agent_loop_result_destroy(&result);

    params.slog = NULL;
    agent_session_add_user(&session, "again");
    agent_loop_run(&params, &result);
    EXPECT(captured_session_id == NULL);
    agent_loop_result_destroy(&result);

    session_log_close(slog);
    agent_session_free(&session);
}

struct loop_test_ctx {
    int tools_seen;
    int tools_run;
    int tools_skipped;
    int tools_refused;
    int turn_begins;
    int compactions;
    int compact_succeeds;
    enum compact_reason compact_reason;
    int checkpoints;
    int cancel_at;
    int pause_at;
    int continued;
};

static void count_turn_begin(void *user)
{
    struct loop_test_ctx *ctx = user;
    ctx->turn_begins++;
}

static void count_tool(const struct item *call, void *user)
{
    struct loop_test_ctx *ctx = user;
    EXPECT(call->kind == ITEM_TOOL_CALL);
    ctx->tools_seen++;
}

static struct item run_test_tool(const struct item *call, enum agent_loop_tool_action action,
                                 int image_input, void *user)
{
    (void)image_input;
    struct loop_test_ctx *ctx = user;
    /* Results carry the action's provenance, as the frontend dispatchers' do. */
    if (action == AGENT_LOOP_TOOL_RUN) {
        ctx->tools_run++;
        return agent_tool_result_make(call, "handled", NULL);
    }
    if (action == AGENT_LOOP_TOOL_SKIP) {
        ctx->tools_skipped++;
        struct item skipped = agent_tool_result_make(call, INTERRUPT_MARKER, NULL);
        skipped.origin = ITEM_ORIGIN_SKIPPED;
        return skipped;
    }
    ctx->tools_refused++;
    struct item refused = agent_tool_result_make(call, "refused", NULL);
    refused.origin = ITEM_ORIGIN_REFUSED;
    return refused;
}

static enum agent_signal cancel_checkpoint(void *user)
{
    struct loop_test_ctx *ctx = user;
    ctx->checkpoints++;
    if (ctx->cancel_at > 0 && ctx->checkpoints >= ctx->cancel_at)
        return AGENT_SIGNAL_ABORT;
    if (ctx->pause_at > 0 && ctx->checkpoints >= ctx->pause_at)
        return AGENT_SIGNAL_PAUSE;
    return AGENT_SIGNAL_NONE;
}

static int count_compaction(enum compact_reason reason, void *user)
{
    struct loop_test_ctx *ctx = user;
    ctx->compactions++;
    ctx->compact_reason = reason;
    return ctx->compact_succeeds;
}

static void session_enable_tools(struct agent_session *session)
{
    session->tools = xcalloc(1, sizeof(*session->tools));
    session->tools[0].name = "read";
    session->n_tools = 1;
}

static struct agent_loop_result run_chain_hookless(struct agent_session *session,
                                                   struct provider *provider,
                                                   struct loop_test_ctx *ctx, int max_turns)
{
    struct agent_loop_params params = {
        .session = session,
        .provider = provider,
        .max_turns = max_turns,
        .hooks = {.user = ctx,
                  .checkpoint = (ctx->cancel_at || ctx->pause_at) ? cancel_checkpoint : NULL},
    };
    struct agent_loop_result result;
    agent_loop_run(&params, &result);
    return result;
}

/* A served retry is its own request: the loop appends one usage record per attempt, the terminal
 * response's last, so the newest usage record still measures the context window. */
static void test_loop_records_usage_per_served_attempt(void)
{
    struct agent_session session;
    session_init(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = scripted_stream};
    struct loop_test_ctx ctx = {0};
    script = SCRIPT_RETRY_THEN_COMPLETE;

    struct agent_loop_result result = run_chain_hookless(&session, &provider, &ctx, 4);
    EXPECT(result.outcome == AGENT_LOOP_COMPLETE);
    EXPECT(session.n_items >= 2);
    const struct item *terminal = &session.items[session.n_items - 1];
    const struct item *retried = &session.items[session.n_items - 2];
    EXPECT(terminal->kind == ITEM_TURN_USAGE && terminal->usage->usage.input_tokens == 100);
    EXPECT(retried->kind == ITEM_TURN_USAGE && retried->usage->usage.input_tokens == 40);
    EXPECT(agent_session_last_context_tokens(&session) == 120);

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
}

static struct agent_loop_result run_chain(struct agent_session *session, struct provider *provider,
                                          struct loop_test_ctx *ctx, int max_turns)
{
    struct agent_loop_params params = {
        .session = session,
        .provider = provider,
        .max_turns = max_turns,
        .continued = ctx->continued,
        .hooks =
            {
                .user = ctx,
                .turn_begin = count_turn_begin,
                .checkpoint = (ctx->cancel_at || ctx->pause_at) ? cancel_checkpoint : NULL,
                .tool_seen = count_tool,
                .tool_call = run_test_tool,
                .compact = count_compaction,
            },
    };
    struct agent_loop_result result;
    agent_loop_run(&params, &result);
    return result;
}

static void test_loop_runs_tool_chain(void)
{
    struct agent_session session;
    session_init(&session);
    session_enable_tools(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = chain_stream};
    struct loop_test_ctx ctx = {0};
    chain_turn = 0;
    chain_two_tools = 0;

    /* max_turns 0 is unlimited, not a zero-turn cap. */
    struct agent_loop_result result = run_chain(&session, &provider, &ctx, 0);
    /* One tool turn must continue into one text-only turn, with frontend
     * begin and accounting hooks firing once per turn; context reflects the
     * latest turn rather than a sum. */
    EXPECT(result.outcome == AGENT_LOOP_COMPLETE);
    EXPECT(result.turns == 2 && ctx.turn_begins == 2);
    EXPECT(result.last_context_tokens == 22);
    EXPECT(ctx.tools_seen == 1 && ctx.tools_run == 1);
    /* The returned range is presentation-safe: final streamed text only, not
     * its usage record or any prior call/result items. */
    EXPECT(result.final_items_to == result.final_items_from + 1);
    EXPECT_STR_EQ(session.items[result.final_items_from].text, "finished");

    int boundaries = 0;
    int tool_results = 0;
    int usage_items = 0;
    for (size_t i = 0; i < session.n_items; i++) {
        boundaries += session.items[i].kind == ITEM_TURN_BOUNDARY;
        tool_results += session.items[i].kind == ITEM_TOOL_RESULT;
        usage_items += session.items[i].kind == ITEM_TURN_USAGE;
    }
    /* Transcript structure stays one boundary and one usage record per provider
     * turn, with a matching result for every call. */
    EXPECT(boundaries == 2);
    EXPECT(tool_results == 1);
    EXPECT(usage_items == 2);

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
}

static void test_loop_enforces_max_turns(void)
{
    struct agent_session session;
    session_init(&session);
    session_enable_tools(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = chain_stream};
    struct loop_test_ctx ctx = {0};
    chain_turn = 0;
    chain_two_tools = 0;

    struct agent_loop_result result = run_chain(&session, &provider, &ctx, 1);
    /* The cap prevents the follow-up provider request, but the accepted turn's
     * tool call still needs execution and a matching result in history. */
    EXPECT(result.outcome == AGENT_LOOP_MAX_TURNS);
    EXPECT(result.turns == 1 && chain_turn == 1);
    EXPECT(ctx.tools_run == 1);

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
}

static void test_loop_cancels_tool_batch(void)
{
    struct agent_session session;
    session_init(&session);
    session_enable_tools(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = chain_stream};
    /* Checkpoints: after stream, before c1, before c2. */
    struct loop_test_ctx ctx = {.cancel_at = 3};
    chain_turn = 0;
    chain_two_tools = 1;

    struct agent_loop_result result = run_chain(&session, &provider, &ctx, 4);
    /* Cancellation between calls runs the completed prefix, skips the suffix,
     * and still pairs the whole batch so resumed history is valid. */
    EXPECT(result.outcome == AGENT_LOOP_INTERRUPTED);
    EXPECT(result.abort_marker_placed);
    EXPECT(ctx.tools_seen == 2);
    EXPECT(ctx.tools_run == 1);
    EXPECT(ctx.tools_skipped == 1);
    /* The interrupted result carries the stop marker; the usage record remains last
     * so it continues to describe the complete provider turn. */
    EXPECT_STR_EQ(session.items[session.n_items - 2].output, INTERRUPT_MARKER);
    EXPECT(session.items[session.n_items - 1].kind == ITEM_TURN_USAGE);

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
}

static void test_loop_cancel_still_refuses_disabled_tool(void)
{
    struct agent_session session;
    session_init(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = chain_stream};
    /* Cancellation is first observed immediately before c1. */
    struct loop_test_ctx ctx = {.cancel_at = 2};
    chain_turn = 0;
    chain_two_tools = 0;

    struct agent_loop_result result = run_chain(&session, &provider, &ctx, 4);
    /* The checkpoint must still run, but disabled-tool refusal takes precedence:
     * a malformed backend call is never represented as an ordinary skipped
     * tool that might hide the raw-mode policy violation. */
    EXPECT(result.outcome == AGENT_LOOP_INTERRUPTED);
    EXPECT(ctx.tools_run == 0 && ctx.tools_skipped == 0);
    EXPECT(ctx.tools_refused == 1);

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
}

/* Hookless results still need action provenance; otherwise history replay presents refused or
 * skipped calls as executed. */
static void test_hookless_fallback_stamps_origins(void)
{
    /* No tools advertised (session_enable_tools not called) → the call is
     * refused unrun. */
    struct agent_session session;
    session_init(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = chain_stream};
    struct loop_test_ctx ctx = {0};
    chain_turn = 0;
    chain_two_tools = 0;

    struct agent_loop_result result = run_chain_hookless(&session, &provider, &ctx, 4);
    const struct item *refusal = NULL;
    for (size_t i = 0; i < session.n_items; i++)
        if (session.items[i].kind == ITEM_TOOL_RESULT)
            refusal = &session.items[i];
    EXPECT(refusal != NULL);
    EXPECT_STR_EQ(refusal->output, REFUSED_RESULT);
    EXPECT(refusal->origin == ITEM_ORIGIN_REFUSED);
    agent_loop_result_destroy(&result);
    agent_session_free(&session);

    /* Same for a batch cut short by a cancel: skipped, not run. */
    session_init(&session);
    session_enable_tools(&session);
    agent_session_add_user(&session, "start");
    struct loop_test_ctx cancel_ctx = {.cancel_at = 3};
    chain_turn = 0;
    chain_two_tools = 1;

    struct agent_loop_result cancelled = run_chain_hookless(&session, &provider, &cancel_ctx, 4);
    const struct item *skipped = NULL;
    for (size_t i = 0; i < session.n_items; i++)
        if (session.items[i].kind == ITEM_TOOL_RESULT &&
            strcmp(session.items[i].output, INTERRUPT_MARKER) == 0)
            skipped = &session.items[i];
    EXPECT(skipped != NULL);
    EXPECT(skipped->origin == ITEM_ORIGIN_SKIPPED);
    agent_loop_result_destroy(&cancelled);
    agent_session_free(&session);
}

static void test_loop_pause_runs_whole_batch(void)
{
    struct agent_session session;
    session_init(&session);
    session_enable_tools(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = chain_stream};
    /* Pause is first observed at the post-stream checkpoint, before any
     * tool has launched. */
    struct loop_test_ctx ctx = {.pause_at = 1};
    chain_turn = 0;
    chain_two_tools = 1;

    struct agent_loop_result result = run_chain(&session, &provider, &ctx, 4);
    /* A pause must not cancel in-flight work: the whole accepted batch still
     * runs and the stop lands at the seam, before the follow-up request. */
    EXPECT(result.outcome == AGENT_LOOP_PAUSED);
    EXPECT(chain_turn == 1);
    EXPECT(ctx.tools_run == 2 && ctx.tools_skipped == 0);
    EXPECT(!result.abort_marker_placed);

    /* The seam is clean: every call paired, no interrupt markers anywhere,
     * usage record trailing — history a later run can continue verbatim. */
    int calls = 0;
    int results = 0;
    for (size_t i = 0; i < session.n_items; i++) {
        calls += session.items[i].kind == ITEM_TOOL_CALL;
        results += session.items[i].kind == ITEM_TOOL_RESULT;
        if (session.items[i].kind == ITEM_ASSISTANT_MESSAGE)
            EXPECT(strcmp(session.items[i].text, INTERRUPT_MARKER) != 0);
        if (session.items[i].kind == ITEM_TOOL_RESULT)
            EXPECT_STR_EQ(session.items[i].output, "handled");
    }
    EXPECT(calls == 2 && results == 2);
    EXPECT(session.items[session.n_items - 1].kind == ITEM_TURN_USAGE);

    /* Resuming the paused history runs the follow-up turn to completion. */
    agent_session_add_boundary(&session);
    struct loop_test_ctx resume_ctx = {0};
    struct agent_loop_result resumed = run_chain(&session, &provider, &resume_ctx, 4);
    EXPECT(resumed.outcome == AGENT_LOOP_COMPLETE);
    EXPECT_STR_EQ(session.items[resumed.final_items_from].text, "finished");

    agent_loop_result_destroy(&resumed);
    agent_loop_result_destroy(&result);
    agent_session_free(&session);
}

/* A stream that ends without emitting any event — the shape a soft
 * interrupt leaves when the frontend tick cancels a request that had
 * produced no content yet (still prefilling). */
static int silent_stream(struct provider *p, const struct context *ctx, const char *model,
                         stream_cb cb, void *user, http_tick_cb tick, void *tick_user)
{
    (void)p;
    (void)model;
    (void)cb;
    (void)user;
    (void)tick;
    (void)tick_user;
    EXPECT(ctx != NULL);
    return 0;
}

static void test_loop_pause_preempts_empty_turn(void)
{
    struct agent_session session;
    session_init(&session);
    session_enable_tools(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = silent_stream};
    struct loop_test_ctx ctx = {.pause_at = 1};

    struct agent_loop_result result = run_chain(&session, &provider, &ctx, 4);
    /* An empty turn under a pause request is a pre-empted request, not a
     * completion: pause with history untouched so a resume re-sends it. */
    EXPECT(result.outcome == AGENT_LOOP_PAUSED);
    EXPECT(!result.abort_marker_placed);
    EXPECT(session.n_items == 2); /* boundary + user message only */

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
}

/* Turn 1 emits a tool call and completes; turn 2 emits nothing — the shape
 * of a follow-up request pre-empted by a soft interrupt during prefill. */
static int chain_then_silent_stream(struct provider *p, const struct context *ctx,
                                    const char *model, stream_cb cb, void *user, http_tick_cb tick,
                                    void *tick_user)
{
    (void)p;
    (void)model;
    (void)tick;
    (void)tick_user;
    EXPECT(ctx != NULL);
    chain_turn++;
    if (chain_turn > 1)
        return 0;
    emit_tool_call(cb, user, "c1");
    emit_done(cb, user, usage_tokens(10, 2));
    return 0;
}

static void test_loop_pause_preempts_follow_up_leaves_no_boundary(void)
{
    struct agent_session session;
    session_init(&session);
    session_enable_tools(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = chain_then_silent_stream};
    /* Turn 1 checkpoints: post-stream, pre-c1, final. The pause is first
     * observed at turn 2's post-stream checkpoint. */
    struct loop_test_ctx ctx = {.pause_at = 4};
    chain_turn = 0;

    struct agent_loop_result result = run_chain(&session, &provider, &ctx, 4);
    /* The pre-empted follow-up turn must leave no trace: no dangling
     * boundary (which the transcript would render as an empty turn), no
     * marker, no usage record — history still ends at turn 1's seam. */
    EXPECT(result.outcome == AGENT_LOOP_PAUSED);
    EXPECT(session.items[session.n_items - 1].kind == ITEM_TURN_USAGE);

    int boundaries = 0;
    for (size_t i = 0; i < session.n_items; i++)
        boundaries += session.items[i].kind == ITEM_TURN_BOUNDARY;
    EXPECT(boundaries == 1); /* only the user message's */

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
}

static void test_loop_continued_run_owes_boundary(void)
{
    /* A continued run (empty-send resume): the first turn extends the prior
     * seam, so once it leaves items it owes a boundary like a follow-up. */
    struct agent_session session;
    session_init(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = scripted_stream};
    script = SCRIPT_COMPLETE;
    struct loop_test_ctx ctx = {.continued = 1};

    struct agent_loop_result result = run_chain(&session, &provider, &ctx, 4);
    EXPECT(result.outcome == AGENT_LOOP_COMPLETE);
    int boundaries = 0;
    for (size_t i = 0; i < session.n_items; i++)
        boundaries += session.items[i].kind == ITEM_TURN_BOUNDARY;
    EXPECT(boundaries == 2); /* the user message's, plus the continued turn's */

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
}

static void test_loop_continued_preempted_run_leaves_no_boundary(void)
{
    /* A continued run pre-empted again during prefill must stay traceless —
     * an eagerly appended boundary here is exactly the dangling empty turn
     * the lazy scheme exists to avoid. */
    struct agent_session session;
    session_init(&session);
    session_enable_tools(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = silent_stream};
    struct loop_test_ctx ctx = {.pause_at = 1, .continued = 1};

    struct agent_loop_result result = run_chain(&session, &provider, &ctx, 4);
    EXPECT(result.outcome == AGENT_LOOP_PAUSED);
    EXPECT(session.n_items == 2); /* boundary + user message only */

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
}

/* Turn 1 emits a tool call and completes; turn 2's attempt dies with banked retry
 * usage and the pause cancels the redo — no terminal event, nothing assembled. */
static int chain_then_retry_paused_stream(struct provider *p, const struct context *ctx,
                                          const char *model, stream_cb cb, void *user,
                                          http_tick_cb tick, void *tick_user)
{
    (void)p;
    (void)model;
    (void)tick;
    (void)tick_user;
    EXPECT(ctx != NULL);
    chain_turn++;
    if (chain_turn == 1) {
        emit_tool_call(cb, user, "c1");
        emit_done(cb, user, usage_tokens(10, 2));
        return 0;
    }
    struct stream_usage retry_usage = usage_tokens(40, -1);
    emit_retry(cb, user, &retry_usage);
    return 0;
}

static void test_loop_paused_retry_usage_keeps_boundary(void)
{
    struct agent_session session;
    session_init(&session);
    session_enable_tools(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = chain_then_retry_paused_stream};
    struct loop_test_ctx ctx = {.pause_at = 4};
    chain_turn = 0;

    struct agent_loop_result result = run_chain(&session, &provider, &ctx, 4);
    /* The pre-empted follow-up assembled nothing, but its dead attempt banked billable
     * usage: that record is retained and owes its boundary, or it would read as part of
     * turn 1. */
    EXPECT(result.outcome == AGENT_LOOP_PAUSED);
    EXPECT(session.items[session.n_items - 1].kind == ITEM_TURN_USAGE);
    EXPECT(session.items[session.n_items - 1].usage->usage.input_tokens == 40);
    EXPECT(session.items[session.n_items - 2].kind == ITEM_TURN_BOUNDARY);

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
}

/* Turn 1 emits a tool call and completes; turn 2 streams only reasoning
 * before the frontend tick cancels it — no terminal event. */
static int chain_then_thinking_cancelled_stream(struct provider *p, const struct context *ctx,
                                                const char *model, stream_cb cb, void *user,
                                                http_tick_cb tick, void *tick_user)
{
    (void)p;
    (void)model;
    (void)tick;
    (void)tick_user;
    EXPECT(ctx != NULL);
    chain_turn++;
    if (chain_turn == 1) {
        emit_tool_call(cb, user, "c1");
        emit_done(cb, user, usage_tokens(10, 2));
        return 0;
    }
    emit_reasoning(cb, user, "half a thought");
    return 0;
}

static void test_loop_cancelled_thinking_turn_leaves_no_trace(void)
{
    struct agent_session session;
    session_init(&session);
    session_enable_tools(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = chain_then_thinking_cancelled_stream};
    /* Turn 1 checkpoints: post-stream, pre-c1, final. The cancel is first
     * observed at turn 2's post-stream checkpoint. */
    struct loop_test_ctx ctx = {.cancel_at = 4};
    chain_turn = 0;

    struct agent_loop_result result = run_chain(&session, &provider, &ctx, 4);
    /* The interrupted thinking-only turn evaporates like a pre-empting pause:
     * no dangling boundary, no marker, no reasoning item — history still ends
     * at turn 1's seam, so an empty-send resume re-issues the request. */
    EXPECT(result.outcome == AGENT_LOOP_INTERRUPTED);
    EXPECT(!result.abort_marker_placed);
    EXPECT(session.items[session.n_items - 1].kind == ITEM_TURN_USAGE);

    int boundaries = 0;
    for (size_t i = 0; i < session.n_items; i++) {
        boundaries += session.items[i].kind == ITEM_TURN_BOUNDARY;
        EXPECT(session.items[i].kind != ITEM_REASONING);
        if (session.items[i].kind == ITEM_ASSISTANT_MESSAGE)
            EXPECT(strcmp(session.items[i].text, INTERRUPT_MARKER) != 0);
    }
    EXPECT(boundaries == 1); /* only the user message's */

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
}

static void test_loop_cancelled_retry_usage_keeps_boundary(void)
{
    struct agent_session session;
    session_init(&session);
    session_enable_tools(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = chain_then_retry_paused_stream};
    struct loop_test_ctx ctx = {.cancel_at = 4};
    chain_turn = 0;

    struct agent_loop_result result = run_chain(&session, &provider, &ctx, 4);
    /* The cancelled follow-up assembled nothing, but its dead attempt banked
     * billable usage: that record is retained and owes its boundary, or it
     * would read as part of turn 1. */
    EXPECT(result.outcome == AGENT_LOOP_INTERRUPTED);
    EXPECT(!result.abort_marker_placed);
    EXPECT(session.items[session.n_items - 1].kind == ITEM_TURN_USAGE);
    EXPECT(session.items[session.n_items - 1].usage->usage.input_tokens == 40);
    EXPECT(session.items[session.n_items - 2].kind == ITEM_TURN_BOUNDARY);

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
}

/* Turn 1 emits a tool call; turn 2 completes successfully with no content
 * (EV_DONE only, usage reported) — an empty but real round-trip. */
static int chain_then_empty_done_stream(struct provider *p, const struct context *ctx,
                                        const char *model, stream_cb cb, void *user,
                                        http_tick_cb tick, void *tick_user)
{
    (void)p;
    (void)model;
    (void)tick;
    (void)tick_user;
    EXPECT(ctx != NULL);
    chain_turn++;
    if (chain_turn == 1)
        emit_tool_call(cb, user, "c1");
    emit_done(cb, user, usage_tokens(10 * chain_turn, 2));
    return 0;
}

static void test_loop_empty_completion_keeps_boundary(void)
{
    struct agent_session session;
    session_init(&session);
    session_enable_tools(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = chain_then_empty_done_stream};
    struct loop_test_ctx ctx = {0};
    chain_turn = 0;

    struct agent_loop_result result = run_chain(&session, &provider, &ctx, 4);
    /* An empty but *completed* follow-up is a real round-trip: it owes its
     * own boundary so its usage record isn't attributed to the preceding
     * tool turn — only a pause-cancelled stream (no EV_DONE) leaves no
     * trace. */
    EXPECT(result.outcome == AGENT_LOOP_COMPLETE);
    EXPECT(result.turns == 2);

    int boundaries = 0;
    int usage_items = 0;
    for (size_t i = 0; i < session.n_items; i++) {
        boundaries += session.items[i].kind == ITEM_TURN_BOUNDARY;
        usage_items += session.items[i].kind == ITEM_TURN_USAGE;
    }
    EXPECT(boundaries == 2);
    EXPECT(usage_items == 2);
    /* The empty turn's representation is exactly boundary + usage record. */
    EXPECT(session.items[session.n_items - 2].kind == ITEM_TURN_BOUNDARY);
    EXPECT(session.items[session.n_items - 1].kind == ITEM_TURN_USAGE);

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
}

static void test_loop_pause_on_final_turn_completes(void)
{
    struct agent_session session;
    session_init(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = scripted_stream};
    script = SCRIPT_COMPLETE;
    struct loop_test_ctx ctx = {.pause_at = 1};

    struct agent_loop_result result = run_chain(&session, &provider, &ctx, 4);
    /* A pause requested during a tool-free response is moot: the user turn
     * finishes right here and there is nothing left to resume. */
    EXPECT(result.outcome == AGENT_LOOP_COMPLETE);

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
}

static void test_loop_pause_defers_seam_compaction(void)
{
    config_set_override("compact.auto", "1");
    config_set_override("compact.threshold", "50");
    config_set_override("context_limit", "10");

    struct agent_session session;
    session_init(&session);
    session_enable_tools(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = chain_stream};
    /* Pause lands at the final seam checkpoint (post-stream, pre-c1, final). */
    struct loop_test_ctx ctx = {.pause_at = 3};
    chain_turn = 0;
    chain_two_tools = 0;

    struct agent_loop_result result = run_chain(&session, &provider, &ctx, 4);
    /* A pause returns control without launching new work, even at an
     * over-threshold seam: the owed compaction belongs to the run that
     * continues the turn (the frontend settles it before re-entry). */
    EXPECT(result.outcome == AGENT_LOOP_PAUSED);
    EXPECT(ctx.compactions == 0);

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
    config_set_override("context_limit", NULL);
    config_set_override("compact.threshold", NULL);
    config_set_override("compact.auto", NULL);
}

/* Turn 1 emits a tool call and completes; turn 2 fails before any content
 * but reports billable usage on its EV_ERROR. */
static int chain_then_error_usage_stream(struct provider *p, const struct context *ctx,
                                         const char *model, stream_cb cb, void *user,
                                         http_tick_cb tick, void *tick_user)
{
    (void)p;
    (void)model;
    (void)tick;
    (void)tick_user;
    EXPECT(ctx != NULL);
    chain_turn++;
    if (chain_turn == 1) {
        emit_tool_call(cb, user, "c1");
        emit_done(cb, user, usage_tokens(10, 2));
        return 0;
    }
    struct stream_usage usage = usage_tokens(20, 0);
    emit_error(cb, user, "boom", &usage);
    return 0;
}

static void test_loop_error_with_usage_keeps_boundary(void)
{
    struct agent_session session;
    session_init(&session);
    session_enable_tools(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = chain_then_error_usage_stream};
    struct loop_test_ctx ctx = {0};
    chain_turn = 0;

    struct agent_loop_result result = run_chain(&session, &provider, &ctx, 4);
    /* The failed follow-up produced no content but its reported usage is
     * retained as a usage record — which owes the boundary, or the record would
     * read as part of the preceding tool turn. */
    EXPECT(result.outcome == AGENT_LOOP_PROVIDER_ERROR);
    EXPECT(!result.abort_marker_placed);
    EXPECT(session.items[session.n_items - 1].kind == ITEM_TURN_USAGE);
    EXPECT(session.items[session.n_items - 2].kind == ITEM_TURN_BOUNDARY);

    int boundaries = 0;
    int usage_items = 0;
    for (size_t i = 0; i < session.n_items; i++) {
        boundaries += session.items[i].kind == ITEM_TURN_BOUNDARY;
        usage_items += session.items[i].kind == ITEM_TURN_USAGE;
    }
    EXPECT(boundaries == 2);
    EXPECT(usage_items == 2);

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
}

static void test_loop_reports_provider_error(void)
{
    struct agent_session session;
    session_init(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = scripted_stream};
    script = SCRIPT_PARTIAL_ERROR;
    struct agent_loop_params params = {
        .session = &session,
        .provider = &provider,
        .max_turns = 2,
    };

    struct agent_loop_result result;
    agent_loop_run(&params, &result);
    /* A billed partial failure is resumable: preserve and mark its text, expose
     * the diagnostic, and retain the usage record without continuing. */
    EXPECT(result.outcome == AGENT_LOOP_PROVIDER_ERROR);
    EXPECT_STR_EQ(result.error_message, "stream failed");
    EXPECT(result.turns == 1);
    EXPECT_STR_EQ(session.items[result.final_items_from].text, "partial\n" INTERRUPT_MARKER);
    EXPECT(session.items[session.n_items - 1].kind == ITEM_TURN_USAGE);
    /* Repair marked the partial text, so a resume must speak for the user. */
    EXPECT(result.abort_marker_placed);

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
}

static void test_loop_prestream_error_leaves_no_marker(void)
{
    struct agent_session session;
    session_init(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = scripted_stream};
    script = SCRIPT_PRESTREAM_ERROR;
    struct agent_loop_params params = {
        .session = &session,
        .provider = &provider,
        .max_turns = 2,
    };

    struct agent_loop_result result;
    agent_loop_run(&params, &result);
    /* A failure before any output leaves history untouched — a marker-free
     * stop, so an empty-send resume is a pure retry with nothing appended. */
    EXPECT(result.outcome == AGENT_LOOP_PROVIDER_ERROR);
    EXPECT(!result.abort_marker_placed);
    EXPECT(session.n_items == 2); /* boundary + user message only */

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
}

static void test_loop_requests_mid_chain_compaction(void)
{
    config_set_override("compact.auto", "1");
    config_set_override("compact.threshold", "50");
    config_set_override("context_limit", "10");

    struct agent_session session;
    session_init(&session);
    session_enable_tools(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = chain_stream};
    struct loop_test_ctx ctx = {0};
    chain_turn = 0;
    chain_two_tools = 0;

    struct agent_loop_result result = run_chain(&session, &provider, &ctx, 4);
    /* Crossing the threshold requests compaction only at the tool-continuation
     * seam; the final text-only turn must not trigger another transaction. */
    EXPECT(result.outcome == AGENT_LOOP_COMPLETE);
    EXPECT(ctx.compactions == 1);

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
    config_set_override("context_limit", NULL);
    config_set_override("compact.threshold", NULL);
    config_set_override("compact.auto", NULL);
}

static void test_loop_pause_during_compaction_stops_at_compacted_seam(void)
{
    config_set_override("compact.auto", "1");
    config_set_override("compact.threshold", "50");
    config_set_override("context_limit", "10");

    struct agent_session session;
    session_init(&session);
    session_enable_tools(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = chain_stream};
    /* Pause lands at the checkpoint after compaction (post-stream, pre-c1, final, compacted). */
    struct loop_test_ctx ctx = {.pause_at = 4, .compact_succeeds = 1};
    chain_turn = 0;
    chain_two_tools = 0;

    struct agent_loop_result result = run_chain(&session, &provider, &ctx, 4);
    EXPECT(result.outcome == AGENT_LOOP_PAUSED);
    EXPECT(result.turns == 1);
    EXPECT(ctx.compactions == 1);
    /* The pre-compaction window no longer describes the conversation. */
    EXPECT(result.last_context_tokens == -1);
    EXPECT(!result.abort_marker_placed);

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
    config_set_override("context_limit", NULL);
    config_set_override("compact.threshold", NULL);
    config_set_override("compact.auto", NULL);
}

static void test_loop_skips_compaction_after_last_allowed_turn(void)
{
    config_set_override("compact.auto", "1");
    config_set_override("compact.threshold", "50");
    config_set_override("context_limit", "10");

    struct agent_session session;
    session_init(&session);
    session_enable_tools(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = chain_stream};
    struct loop_test_ctx ctx = {0};
    chain_turn = 0;
    chain_two_tools = 0;

    /* The over-threshold seam ends the run, so nothing would use the summary yet. */
    struct agent_loop_result result = run_chain(&session, &provider, &ctx, 1);
    EXPECT(result.outcome == AGENT_LOOP_MAX_TURNS);
    EXPECT(ctx.compactions == 0);
    EXPECT(compact_due(&session, &provider, NULL));

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
    config_set_override("context_limit", NULL);
    config_set_override("compact.threshold", NULL);
    config_set_override("compact.auto", NULL);
}

/* One letter per request: R is rejected as too large, P likewise after some text, L stops at a
 * length limit, T calls a tool, and A answers. */
static const char *overflow_script;

static int overflow_stream(struct provider *p, const struct context *ctx, const char *model,
                           stream_cb cb, void *user, http_tick_cb tick, void *tick_user)
{
    (void)p;
    (void)ctx;
    (void)model;
    (void)tick;
    (void)tick_user;
    char step = *overflow_script ? *overflow_script++ : 'A';
    if (step == 'R' || step == 'P' || step == 'L') {
        if (step == 'P')
            emit_text(cb, user, "partial");
        struct stream_event ev = {
            .kind = EV_ERROR,
            .u.error = {.message = "context exceeded",
                        .kind = step == 'L' ? API_ERROR_LENGTH_LIMIT : API_ERROR_CONTEXT_OVERFLOW},
        };
        cb(&ev, user);
        return 0;
    }
    if (step == 'T')
        emit_tool_call(cb, user, "c1");
    else
        emit_text(cb, user, "answer");
    emit_done(cb, user, usage_tokens(10, 2));
    return 0;
}

static struct agent_loop_result run_overflow(struct agent_session *session,
                                             struct loop_test_ctx *ctx, const char *script,
                                             int max_turns)
{
    struct provider provider = {.name = "test", .stream = overflow_stream};
    overflow_script = script;
    session_init(session);
    session_enable_tools(session);
    agent_session_add_user(session, "start");
    return run_chain(session, &provider, ctx, max_turns);
}

/* A rejected request is compacted and re-issued as a follow-up turn, beyond max_turns. */
static void test_loop_compacts_after_overflow(void)
{
    config_set_override("compact.auto", "1");
    struct agent_session session;
    struct loop_test_ctx ctx = {.compact_succeeds = 1};

    struct agent_loop_result result = run_overflow(&session, &ctx, "RA", 1);
    EXPECT(result.outcome == AGENT_LOOP_COMPLETE);
    EXPECT(result.error_message == NULL);
    EXPECT(ctx.compactions == 1);
    EXPECT(ctx.compact_reason == COMPACT_OVERFLOW);
    EXPECT(result.turns == 2);
    EXPECT_STR_EQ(session.items[result.final_items_from].text, "answer");
    EXPECT(session.items[result.final_items_from - 1].kind == ITEM_TURN_BOUNDARY);

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
    config_set_override("compact.auto", NULL);
}

/* Once a tool batch fits after compacting, the next rejection is compacted too. */
static void test_loop_compacts_again_after_progress(void)
{
    config_set_override("compact.auto", "1");
    struct agent_session session;
    struct loop_test_ctx ctx = {.compact_succeeds = 1};

    struct agent_loop_result result = run_overflow(&session, &ctx, "RTTRA", 0);
    EXPECT(result.outcome == AGENT_LOOP_COMPLETE);
    EXPECT(ctx.compactions == 2);

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
    config_set_override("compact.auto", NULL);
}

/* Without a tool batch fitting since compacting, another rejection ends the run with its error. */
static void test_loop_stops_compacting_without_progress(void)
{
    config_set_override("compact.auto", "1");
    const char *scripts[] = {"RR", "RTR"};
    for (size_t i = 0; i < sizeof(scripts) / sizeof(scripts[0]); i++) {
        struct agent_session session;
        struct loop_test_ctx ctx = {.compact_succeeds = 1};
        struct agent_loop_result result = run_overflow(&session, &ctx, scripts[i], 0);
        EXPECT(result.outcome == AGENT_LOOP_PROVIDER_ERROR);
        EXPECT(ctx.compactions == 1);
        EXPECT_STR_EQ(result.error_message, "context exceeded");
        agent_loop_result_destroy(&result);
        agent_session_free(&session);
    }
    config_set_override("compact.auto", NULL);
}

/* A partial reply stays in history, marked, whether or not compacting rescues the request. */
static void test_loop_keeps_partial_reply_when_compacting(void)
{
    config_set_override("compact.auto", "1");
    const struct {
        int compact_succeeds;
        enum agent_loop_outcome outcome;
    } cases[] = {{1, AGENT_LOOP_COMPLETE}, {0, AGENT_LOOP_PROVIDER_ERROR}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        struct agent_session session;
        struct loop_test_ctx ctx = {.compact_succeeds = cases[i].compact_succeeds};
        struct agent_loop_result result = run_overflow(&session, &ctx, "PA", 1);
        EXPECT(result.outcome == cases[i].outcome);
        EXPECT(ctx.compactions == 1);
        EXPECT_STR_EQ(session.items[2].text, "partial\n" INTERRUPT_MARKER);
        EXPECT(session.items[2].origin == ITEM_ORIGIN_INTERRUPTED);
        agent_loop_result_destroy(&result);
        agent_session_free(&session);
    }
    config_set_override("compact.auto", NULL);
}

/* A length limit means a full context only while the model's window is unknown. */
static void test_loop_compacts_after_length_limit_on_unknown_window(void)
{
    config_set_override("compact.auto", "1");
    struct agent_session session;
    struct loop_test_ctx unknown = {.compact_succeeds = 1};
    struct agent_loop_result result = run_overflow(&session, &unknown, "LA", 1);
    EXPECT(result.outcome == AGENT_LOOP_COMPLETE);
    EXPECT(unknown.compactions == 1);
    agent_loop_result_destroy(&result);
    agent_session_free(&session);

    config_set_override("context_limit", "1000000");
    struct loop_test_ctx known = {.compact_succeeds = 1};
    result = run_overflow(&session, &known, "LA", 1);
    EXPECT(result.outcome == AGENT_LOOP_PROVIDER_ERROR);
    EXPECT(known.compactions == 0);
    agent_loop_result_destroy(&result);
    agent_session_free(&session);
    config_set_override("context_limit", NULL);
    config_set_override("compact.auto", NULL);
}

/* The rejection is reported when compacting fails, is switched off, or was suspended after
 * repeated failures. */
static void test_loop_reports_unrecovered_overflow(void)
{
    struct agent_session session;
    config_set_override("compact.auto", "1");
    struct loop_test_ctx failing = {.compact_succeeds = 0};
    struct agent_loop_result result = run_overflow(&session, &failing, "R", 1);
    EXPECT(result.outcome == AGENT_LOOP_PROVIDER_ERROR);
    EXPECT(failing.compactions == 1);
    EXPECT_STR_EQ(result.error_message, "context exceeded");
    agent_loop_result_destroy(&result);
    agent_session_free(&session);

    config_set_override("compact.auto", "0");
    struct loop_test_ctx disabled = {.compact_succeeds = 1};
    result = run_overflow(&session, &disabled, "R", 1);
    EXPECT(result.outcome == AGENT_LOOP_PROVIDER_ERROR);
    EXPECT(disabled.compactions == 0);
    agent_loop_result_destroy(&result);
    agent_session_free(&session);
    config_set_override("compact.auto", "1");

    struct loop_test_ctx suspended = {.compact_succeeds = 1};
    struct provider provider = {.name = "test", .stream = overflow_stream};
    overflow_script = "R";
    session_init(&session);
    agent_session_add_user(&session, "start");
    session.compact_failures = COMPACT_MAX_AUTO_FAILURES;
    result = run_chain(&session, &provider, &suspended, 1);
    EXPECT(result.outcome == AGENT_LOOP_PROVIDER_ERROR);
    EXPECT(suspended.compactions == 0);
    agent_loop_result_destroy(&result);
    agent_session_free(&session);
    config_set_override("compact.auto", NULL);
}

static void observed_task_note(const char *text, void *user)
{
    EXPECT(text != NULL);
    (*(int *)user)++;
}

static void test_loop_injects_finished_task_note(void)
{
    setenv("HAX_BASH_BACKGROUND_YIELD", "30ms", 1);
    char *launch =
        TOOL_BASH.run("{\"command\":\"sleep 0.1; echo bg-note-done\",\"background\":true}", NULL);
    EXPECT(strstr(launch, "detached as task t") != NULL);
    free(launch);
    unsetenv("HAX_BASH_BACKGROUND_YIELD");

    time_t start = time(NULL);
    while (task_running_count() > 0 && time(NULL) - start < 10) {
        struct timespec ts = {.tv_sec = 0, .tv_nsec = 20 * 1000000L};
        nanosleep(&ts, NULL);
    }
    EXPECT(task_running_count() == 0);

    struct agent_session session;
    session_init(&session);
    agent_session_add_user(&session, "start");
    struct provider provider = {.name = "test", .stream = scripted_stream};
    script = SCRIPT_COMPLETE;
    int notes_seen = 0;
    struct agent_loop_params params = {
        .session = &session,
        .provider = &provider,
        .max_turns = 2,
        .hooks = {.user = &notes_seen, .task_note = observed_task_note},
    };
    struct agent_loop_result result;
    agent_loop_run(&params, &result);
    EXPECT(result.outcome == AGENT_LOOP_COMPLETE);
    EXPECT(notes_seen == 1);

    int note_index = -1;
    for (size_t i = 0; i < session.n_items; i++) {
        if (session.items[i].kind == ITEM_USER_MESSAGE &&
            session.items[i].origin == ITEM_ORIGIN_TASK_NOTE) {
            note_index = (int)i;
            EXPECT(strstr(session.items[i].text, "[task t") != NULL);
            EXPECT(strstr(session.items[i].text, "finished (exit 0)") != NULL);
            /* Announce-only: the output body stays in the registry for a wait to collect. */
            EXPECT(strstr(session.items[i].text, "bg-note-done") == NULL);
        }
    }
    /* The note precedes the response items in this turn's request context. */
    EXPECT(note_index >= 0);
    EXPECT(result.final_items_from > (size_t)note_index);

    agent_loop_result_destroy(&result);
    agent_session_free(&session);
    task_registry_shutdown();
}

int main(void)
{
    /* Outside any repository, so recorded sessions neither run git nor depend on the checkout. */
    EXPECT(chdir(t_tempdir()) == 0);
    /* Loop tests exercise orchestration, not the platform inhibitor helper. */
    config_set_override("keep_awake", "0");
    test_loop_passes_conversation_id_to_provider();
    test_partial_error_is_preserved();
    test_prestream_error_adds_no_marker();
    test_cancelled_tool_call_gets_result();
    test_provider_error_drops_tool_call();
    test_provider_error_drops_reasoning();
    test_cancel_of_thinking_only_turn_leaves_no_trace();
    test_cancel_keeps_text_but_drops_reasoning();
    test_cancel_keeps_sealed_reasoning_with_tool_call();
    test_loop_records_usage_per_served_attempt();
    test_empty_cancel_leaves_no_trace();
    test_loop_runs_tool_chain();
    test_loop_enforces_max_turns();
    test_loop_cancels_tool_batch();
    test_loop_cancel_still_refuses_disabled_tool();
    test_hookless_fallback_stamps_origins();
    test_loop_pause_runs_whole_batch();
    test_loop_pause_preempts_empty_turn();
    test_loop_pause_preempts_follow_up_leaves_no_boundary();
    test_loop_paused_retry_usage_keeps_boundary();
    test_loop_cancelled_thinking_turn_leaves_no_trace();
    test_loop_cancelled_retry_usage_keeps_boundary();
    test_loop_continued_run_owes_boundary();
    test_loop_continued_preempted_run_leaves_no_boundary();
    test_loop_empty_completion_keeps_boundary();
    test_loop_pause_on_final_turn_completes();
    test_loop_pause_defers_seam_compaction();
    test_loop_pause_during_compaction_stops_at_compacted_seam();
    test_loop_skips_compaction_after_last_allowed_turn();
    test_loop_error_with_usage_keeps_boundary();
    test_loop_reports_provider_error();
    test_loop_prestream_error_leaves_no_marker();
    test_loop_requests_mid_chain_compaction();
    test_loop_compacts_after_overflow();
    test_loop_compacts_again_after_progress();
    test_loop_stops_compacting_without_progress();
    test_loop_keeps_partial_reply_when_compacting();
    test_loop_compacts_after_length_limit_on_unknown_window();
    test_loop_reports_unrecovered_overflow();
    test_loop_injects_finished_task_note();
    T_REPORT();
}
