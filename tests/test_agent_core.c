/* SPDX-License-Identifier: MIT */
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "agent_core.h"
#include "catalog.h"
#include "effort.h"
#include "harness.h"
#include "item.h"
#include "loopback.h"
#include "model_meta.h"
#include "probe_fixture.h"
#include "provider.h"
#include "session.h"
#include "tool.h"
#include "turn.h"
#include "xalloc.h"
#include "system/clock.h"

static void test_session_append(void)
{
    struct agent_session session = {0};

    agent_session_append(&session,
                         (struct item){.kind = ITEM_USER_MESSAGE, .text = xstrdup("hello")});
    agent_session_append(&session, (struct item){.kind = ITEM_TURN_BOUNDARY});
    agent_session_append(&session,
                         (struct item){.kind = ITEM_ASSISTANT_MESSAGE, .text = xstrdup("world")});

    EXPECT(session.n_items == 3);
    EXPECT(session.items[0].kind == ITEM_USER_MESSAGE);
    EXPECT_STR_EQ(session.items[0].text, "hello");
    EXPECT(session.items[1].kind == ITEM_TURN_BOUNDARY);
    EXPECT(session.items[2].kind == ITEM_ASSISTANT_MESSAGE);
    EXPECT_STR_EQ(session.items[2].text, "world");

    agent_session_free(&session);
}

static void test_last_response_skips_empty_messages(void)
{
    struct agent_session session = {0};
    EXPECT(agent_session_last_response(&session, 0) == NULL);

    agent_session_append(&session,
                         (struct item){.kind = ITEM_ASSISTANT_MESSAGE, .text = xstrdup("first")});
    agent_session_append(&session,
                         (struct item){.kind = ITEM_USER_MESSAGE, .text = xstrdup("again")});
    agent_session_append(&session,
                         (struct item){.kind = ITEM_ASSISTANT_MESSAGE, .text = xstrdup("")});
    EXPECT_STR_EQ(agent_session_last_response(&session, 0), "first");
    /* Starting after it, as a later user turn does, finds none. */
    EXPECT(agent_session_last_response(&session, 1) == NULL);

    agent_session_free(&session);
}

/* An empty send after a marked stop appends CONTINUE_MARKER as a user item,
 * but it is not a prompt: it extends the turn already counted. Counting it
 * would inflate the history banner and offer /undo a revert point the user
 * never typed. */
static void test_continue_marker_is_not_a_user_turn(void)
{
    struct agent_session session = {0};
    agent_session_add_user(&session, "first");
    agent_session_add_continuation(&session);
    agent_session_append(
        &session, (struct item){.kind = ITEM_ASSISTANT_MESSAGE, .text = xstrdup("r1 continued")});
    agent_session_add_user(&session, "second");

    EXPECT(agent_user_turn_count(&session) == 2);
    EXPECT_STR_EQ(agent_user_turn_text(&session, 0), "first");
    EXPECT_STR_EQ(agent_user_turn_text(&session, 1), "second");

    /* The same text typed by hand is a prompt like any other — provenance is
     * the item's flag, not its bytes, so a user who writes "[continue]" gets a
     * turn they can /undo back to. */
    agent_session_add_user(&session, CONTINUE_MARKER);
    EXPECT(agent_user_turn_count(&session) == 3);
    EXPECT_STR_EQ(agent_user_turn_text(&session, 2), CONTINUE_MARKER);
    agent_session_free(&session);
}

static void test_find_tool(void)
{
    EXPECT(agent_find_tool("read") == &TOOL_READ);
    EXPECT(agent_find_tool("bash") == &TOOL_BASH);
    EXPECT(agent_find_tool("write") == &TOOL_WRITE);
    EXPECT(agent_find_tool("edit") == &TOOL_EDIT);
    EXPECT(agent_find_tool("nonexistent") == NULL);
    EXPECT(agent_find_tool("") == NULL);
}

static void test_set_tools_replaces_and_restores(void)
{
    static const struct tool PROBE = {.def = {.name = "probe"}};
    static const struct tool *const TABLE[] = {&PROBE};

    agent_set_tools(TABLE, 1);
    EXPECT(agent_find_tool("probe") == &PROBE);
    EXPECT(agent_find_tool("read") == NULL);

    agent_set_tools(NULL, 0);
    EXPECT(agent_find_tool("probe") == NULL);
    EXPECT(agent_find_tool("read") == &TOOL_READ);
}

static char *build_test_system_prompt(int raw)
{
    setenv("HAX_MODEL", "model-x", 1);
    struct provider provider = {.name = "test"};
    struct hax_opts opts = {.raw = raw};
    struct agent_session session;
    agent_session_init(&session, &provider, &opts);
    char *prompt = session.system_prompt;
    session.system_prompt = NULL;
    agent_session_free(&session);
    unsetenv("HAX_MODEL");
    return prompt;
}

static void test_build_system_prompt_raw(void)
{
    setenv("HAX_SYSTEM_PROMPT", "ignored", 1);
    char *out = build_test_system_prompt(1);
    EXPECT(out == NULL);
    unsetenv("HAX_SYSTEM_PROMPT");
}

static const char *const SUFFIX_TOGGLES[] = {"HAX_NO_ENV", "HAX_NO_AGENTS_MD", "HAX_NO_SKILLS",
                                             "HAX_NO_SUBAGENTS", "HAX_NO_TASKS"};

static void suffix_sections_off(void)
{
    for (size_t i = 0; i < sizeof(SUFFIX_TOGGLES) / sizeof(*SUFFIX_TOGGLES); i++)
        setenv(SUFFIX_TOGGLES[i], "1", 1);
}

static void suffix_sections_default(void)
{
    for (size_t i = 0; i < sizeof(SUFFIX_TOGGLES) / sizeof(*SUFFIX_TOGGLES); i++)
        unsetenv(SUFFIX_TOGGLES[i]);
}

static void test_build_system_prompt_explicit_empty(void)
{
    /* "" empties the base prompt but keeps the context sections. */
    setenv("HAX_SYSTEM_PROMPT", "", 1);
    suffix_sections_off();
    char *out = build_test_system_prompt(0);
    EXPECT(out == NULL);

    unsetenv("HAX_NO_ENV");
    out = build_test_system_prompt(0);
    EXPECT(out != NULL);
    if (out)
        EXPECT(strncmp(out, "# Environment", 13) == 0);
    free(out);

    unsetenv("HAX_SYSTEM_PROMPT");
    suffix_sections_default();
}

static void test_build_system_prompt_none_sentinel(void)
{
    /* "(none)" suppresses the whole message, context sections included. */
    setenv("HAX_SYSTEM_PROMPT", "(none)", 1);
    setenv("HAX_SYSTEM_PROMPT_APPEND", "ignored", 1);
    suffix_sections_default();
    char *out = build_test_system_prompt(0);
    EXPECT(out == NULL);
    unsetenv("HAX_SYSTEM_PROMPT");
    unsetenv("HAX_SYSTEM_PROMPT_APPEND");
}

static void test_build_system_prompt_append(void)
{
    setenv("HAX_SYSTEM_PROMPT", "BASE", 1);
    setenv("HAX_SYSTEM_PROMPT_APPEND", "EXTRA", 1);
    suffix_sections_off();
    char *out = build_test_system_prompt(0);
    EXPECT(out != NULL);
    if (out)
        EXPECT_STR_EQ(out, "BASE\n\nEXTRA");
    free(out);

    /* An empty base leaves the amendment as the whole prompt. */
    setenv("HAX_SYSTEM_PROMPT", "", 1);
    out = build_test_system_prompt(0);
    EXPECT(out != NULL);
    if (out)
        EXPECT_STR_EQ(out, "EXTRA");
    free(out);

    unsetenv("HAX_SYSTEM_PROMPT");
    unsetenv("HAX_SYSTEM_PROMPT_APPEND");
    suffix_sections_default();
}

static void test_build_system_prompt_from_file(void)
{
    char *path = xasprintf("%s/prompt.md", t_tempdir());
    FILE *fp = fopen(path, "w");
    EXPECT(fp != NULL);
    if (fp) {
        fputs("file prompt\n\n", fp);
        fclose(fp);
    }

    char *value = xasprintf("@%s", path);
    setenv("HAX_SYSTEM_PROMPT", value, 1);
    free(value);
    free(path);

    suffix_sections_off();
    char *out = build_test_system_prompt(0);
    EXPECT(out != NULL);
    if (out)
        EXPECT_STR_EQ(out, "file prompt");
    free(out);

    /* An unreadable @file falls back to the built-in prompt instead of failing the session. */
    setenv("HAX_SYSTEM_PROMPT", "@/nonexistent/prompt.md", 1);
    out = build_test_system_prompt(0);
    EXPECT(out != NULL);
    if (out)
        EXPECT(strncmp(out, "You are hax", 11) == 0);
    free(out);

    unsetenv("HAX_SYSTEM_PROMPT");
    suffix_sections_default();
}

static void test_build_system_prompt_custom_no_suffix(void)
{
    setenv("HAX_SYSTEM_PROMPT", "you are a teapot", 1);
    setenv("HAX_NO_ENV", "1", 1);
    setenv("HAX_NO_AGENTS_MD", "1", 1);
    setenv("HAX_NO_SKILLS", "1", 1);
    setenv("HAX_NO_SUBAGENTS", "1", 1);
    setenv("HAX_NO_TASKS", "1", 1);

    char *out = build_test_system_prompt(0);
    EXPECT(out != NULL);
    if (out)
        EXPECT_STR_EQ(out, "you are a teapot");
    free(out);

    unsetenv("HAX_SYSTEM_PROMPT");
    unsetenv("HAX_NO_ENV");
    unsetenv("HAX_NO_AGENTS_MD");
    unsetenv("HAX_NO_SKILLS");
    unsetenv("HAX_NO_SUBAGENTS");
    unsetenv("HAX_NO_TASKS");
}

static void test_build_system_prompt_default_no_suffix(void)
{
    unsetenv("HAX_SYSTEM_PROMPT");
    setenv("HAX_NO_ENV", "1", 1);
    setenv("HAX_NO_AGENTS_MD", "1", 1);

    char *out = build_test_system_prompt(0);
    EXPECT(out != NULL);
    if (out)
        EXPECT(strncmp(out, "You are hax", 11) == 0);
    free(out);

    unsetenv("HAX_NO_ENV");
    unsetenv("HAX_NO_AGENTS_MD");
}

static void test_build_system_prompt_with_suffix(void)
{
    setenv("HAX_SYSTEM_PROMPT", "PREFIX", 1);
    setenv("HAX_NO_AGENTS_MD", "1", 1);
    unsetenv("HAX_NO_ENV");

    char *out = build_test_system_prompt(0);
    EXPECT(out != NULL);
    if (out) {
        EXPECT(strncmp(out, "PREFIX\n\n", 8) == 0);
        EXPECT(strstr(out, "# Environment") != NULL);
        EXPECT(strstr(out, "- Model: model-x") != NULL);
    }
    free(out);

    unsetenv("HAX_SYSTEM_PROMPT");
    unsetenv("HAX_NO_AGENTS_MD");
}

static const char *const test_effort_levels[] = {"low", "high"};

static size_t test_list_efforts(struct provider *p, const char *const **out)
{
    (void)p;
    *out = test_effort_levels;
    return 2;
}

/* `no_session = auto` splits on provider_def.internal, so these assert
 * against the real registry: "mock" is the internal backend, "anthropic" a
 * user-facing one. HAX_PROVIDER is what agent_provider_id reads first, so it
 * — not p->name — decides when both are set. */
static void test_recording_enabled(void)
{
    struct provider mock = {.name = "mock"};
    struct provider real = {.name = "anthropic"};

    unsetenv("HAX_NO_SESSION");
    unsetenv("HAX_PROVIDER");

    /* auto (unset): real providers record, the dev backend doesn't. */
    EXPECT(agent_recording_enabled(&real) == 1);
    EXPECT(agent_recording_enabled(&mock) == 0);
    /* spelled out, same answers */
    setenv("HAX_NO_SESSION", "auto", 1);
    EXPECT(agent_recording_enabled(&real) == 1);
    EXPECT(agent_recording_enabled(&mock) == 0);

    /* explicit off wins for both — the escape hatch that lets a mock run
     * exercise the session and prompt-history paths it normally skips. */
    setenv("HAX_NO_SESSION", "0", 1);
    EXPECT(agent_recording_enabled(&mock) == 1);
    EXPECT(agent_recording_enabled(&real) == 1);

    /* explicit on wins for both, dev backend or not */
    setenv("HAX_NO_SESSION", "1", 1);
    EXPECT(agent_recording_enabled(&mock) == 0);
    EXPECT(agent_recording_enabled(&real) == 0);

    /* an unparseable value falls back to the auto rule rather than to a
     * fixed answer, so a typo can't silently start recording a mock run. */
    setenv("HAX_NO_SESSION", "banana", 1);
    EXPECT(agent_recording_enabled(&real) == 1);
    EXPECT(agent_recording_enabled(&mock) == 0);
    unsetenv("HAX_NO_SESSION");

    /* the configured id outranks p->name (it's what a resume feeds back to
     * provider_find), and an unknown one is treated as user-facing. */
    setenv("HAX_PROVIDER", "mock", 1);
    EXPECT(agent_recording_enabled(&real) == 0);
    setenv("HAX_PROVIDER", "not-a-provider", 1);
    EXPECT(agent_recording_enabled(&mock) == 1);
    unsetenv("HAX_PROVIDER");

    /* no provider resolved yet (startup before a /provider pick) records */
    EXPECT(agent_recording_enabled(NULL) == 1);
}

static void expect_effort(struct provider *provider, const char *model, const char *expected)
{
    setenv("HAX_MODEL", model, 1);
    struct hax_opts opts = {0};
    struct agent_session session;
    agent_session_init(&session, provider, &opts);
    if (expected)
        EXPECT_STR_EQ(session.effort, expected);
    else
        EXPECT(session.effort == NULL);
    agent_session_free(&session);
    unsetenv("HAX_MODEL");
}

static void test_resolve_effort(void)
{
    struct provider p = {
        .name = "test", .default_effort = "high", .list_efforts = test_list_efforts};

    /* unset → provider default */
    unsetenv("HAX_EFFORT");
    expect_effort(&p, "m", "high");

    /* explicit empty → "force omit" (NULL), even though provider has a default */
    setenv("HAX_EFFORT", "", 1);
    expect_effort(&p, "m", NULL);

    /* non-empty → passes through verbatim */
    setenv("HAX_EFFORT", "low", 1);
    expect_effort(&p, "m", "low");

    /* with no provider default and unset env, returns NULL */
    unsetenv("HAX_EFFORT");
    struct provider p2 = {
        .name = "test", .default_effort = NULL, .list_efforts = test_list_efforts};
    expect_effort(&p2, "m", NULL);

    /* a provider with no effort ladder (NULL hook, or one that reports zero
     * levels) never resolves an effort — even one persisted in config — so a
     * stale value can't leak onto e.g. ollama. */
    setenv("HAX_EFFORT", "high", 1);
    struct provider p3 = {.name = "test", .default_effort = "high", .list_efforts = NULL};
    expect_effort(&p3, "m", NULL);

    /* A stale pick carried over from another backend is rounded onto an
     * offered level (effort_clamp owns the rule) rather than sent verbatim
     * or reverted to the provider default. test_list_efforts offers
     * {low, high}. */
    setenv("HAX_EFFORT", "minimal", 1);
    expect_effort(&p, "m", "low");
    expect_effort(&p2, "m", "low");
    setenv("HAX_EFFORT", "xhigh", 1);
    expect_effort(&p2, "m", "high");
    /* A name with no place in the ladder can't be clamped, so the provider
     * default answers — and when there is none, nothing is sent. */
    setenv("HAX_EFFORT", "ludicrous", 1);
    expect_effort(&p, "m", "high");
    expect_effort(&p2, "m", NULL);
    unsetenv("HAX_EFFORT");
}

static const char *const RESYNC_LADDER[] = {"low", "medium", "high", "max"};

static size_t resync_list_efforts(struct provider *p, const char *const **out)
{
    (void)p;
    *out = RESYNC_LADDER;
    return sizeof(RESYNC_LADDER) / sizeof(RESYNC_LADDER[0]);
}

/* What a landing probe publishes: this model stops at "high". */
static void store_efforts_up_to_high(struct provider *provider)
{
    struct model_info m;
    model_info_init(&m);
    m.id = xstrdup("model-a");
    effort_set_add(&m.efforts, "low");
    effort_set_add(&m.efforts, "medium");
    effort_set_add(&m.efforts, "high");
    model_meta_store(provider, &m);
    model_info_clear(&m);
}

/* A session configured for "max" before the provider has reported anything. */
static void init_resync_session(struct agent_session *session, struct provider *provider)
{
    setenv("HAX_MODEL", "model-a", 1);
    setenv("HAX_EFFORT", "max", 1);
    struct hax_opts opts = {0};
    agent_session_init(session, provider, &opts);
    unsetenv("HAX_MODEL");
}

/* The probe behind a narrowing runs in the background, so a session resolves its effort before
 * any answer exists. The next user turn has to pick the answer up: nothing else re-resolves until
 * the user switches something. */
static void test_resync_effort_follows_late_metadata(void)
{
    struct provider provider = {.name = "test", .list_efforts = resync_list_efforts};
    struct agent_session session;
    init_resync_session(&session, &provider);
    EXPECT_STR_EQ(session.effort, "max");
    char *prev = (char *)"sentinel";
    EXPECT(agent_session_resync_effort(&session, &provider, NULL, &prev) == 0);
    EXPECT(prev == NULL); /* nothing replaced, nothing handed back */

    /* The replaced value comes back for the frontend's note, since the banner still shows it. */
    store_efforts_up_to_high(&provider);
    EXPECT(agent_session_resync_effort(&session, &provider, NULL, &prev) == 1);
    EXPECT_STR_EQ(session.effort, "high");
    EXPECT_STR_EQ(prev, "max");
    free(prev);
    EXPECT(agent_session_resync_effort(&session, &provider, NULL, NULL) == 0);

    unsetenv("HAX_EFFORT");
    agent_session_free(&session);
    model_meta_release(&provider);
}

/* A log opened with the startup effort records the resynced one, which the next request sends. */
static void test_resync_effort_stages_log_selection(void)
{
    setenv("XDG_STATE_HOME", t_tempdir(), 1);
    struct provider provider = {.name = "test", .list_efforts = resync_list_efforts};
    struct agent_session session;
    init_resync_session(&session, &provider);
    struct session_log *log = session_log_open("test", "model-a", NULL, session.effort, NULL);
    EXPECT(log != NULL);

    store_efforts_up_to_high(&provider);
    EXPECT(agent_session_resync_effort(&session, &provider, log, NULL) == 1);
    struct item prompt = {.kind = ITEM_USER_MESSAGE, .text = (char *)"hi"};
    session_log_append(log, &prompt, 1);
    char *path = xstrdup(session_log_path(log));
    session_log_close(log);

    struct session_meta meta;
    EXPECT(session_read_meta(path, &meta) == 0);
    EXPECT_STR_EQ(meta.effort, "high");
    session_meta_free(&meta);
    free(path);
    unsetenv("HAX_EFFORT");
    agent_session_free(&session);
    model_meta_release(&provider);
}

static char *test_model_label(struct provider *p, const char *model)
{
    (void)p;
    (void)model;
    return xstrdup("short-model");
}

static void test_session_init_model_label(void)
{
    setenv("HAX_MODEL", "/models/long-model.gguf", 1);
    setenv("HAX_SYSTEM_PROMPT", "PREFIX", 1);
    setenv("HAX_NO_AGENTS_MD", "1", 1);
    unsetenv("HAX_NO_ENV");

    struct provider p = {.name = "test", .model_label = test_model_label};
    struct hax_opts opts = {0};
    struct agent_session s;
    agent_session_init(&s, &p, &opts);
    EXPECT_STR_EQ(s.model, "/models/long-model.gguf");
    EXPECT_STR_EQ(s.model_label, "short-model");
    EXPECT(s.system_prompt != NULL && strstr(s.system_prompt, "- Model: short-model") != NULL);
    EXPECT(s.system_prompt != NULL && strstr(s.system_prompt, "/models/long-model.gguf") == NULL);

    agent_session_free(&s);
    unsetenv("HAX_MODEL");
    unsetenv("HAX_SYSTEM_PROMPT");
    unsetenv("HAX_NO_AGENTS_MD");
}

static void test_session_init_raw(void)
{
    setenv("HAX_MODEL", "m-raw", 1);
    setenv("HAX_SYSTEM_PROMPT", "ignored", 1);

    struct provider p = {.name = "test", .default_model = NULL};
    struct hax_opts opts = {.raw = 1};

    struct agent_session s;
    agent_session_init(&s, &p, &opts);
    EXPECT(s.system_prompt == NULL);
    EXPECT(s.tools == NULL);
    EXPECT(s.n_tools == 0);
    EXPECT_STR_EQ(s.model, "m-raw");

    struct context ctx = agent_session_context(&s);
    EXPECT(ctx.system_prompt == NULL);
    EXPECT(ctx.tools == NULL);
    EXPECT(ctx.n_tools == 0);

    agent_session_free(&s);
    unsetenv("HAX_MODEL");
    unsetenv("HAX_SYSTEM_PROMPT");
}

static void test_session_init_missing_model(void)
{
    unsetenv("HAX_MODEL");
    struct provider p = {.name = "test"};
    struct hax_opts opts = {0};

    struct agent_session s;
    agent_session_init(&s, &p, &opts);
    EXPECT(s.model == NULL);
    agent_session_free(&s);
}

static void test_session_init_missing_provider(void)
{
    unsetenv("HAX_MODEL");
    unsetenv("HAX_EFFORT");
    setenv("HAX_SYSTEM_PROMPT", "", 1);
    struct hax_opts opts = {0};

    struct agent_session s;
    agent_session_init(&s, NULL, &opts);
    EXPECT(s.model == NULL);
    EXPECT(s.provider_id == NULL);
    EXPECT(s.effort == NULL);
    agent_session_free(&s);

    unsetenv("HAX_SYSTEM_PROMPT");
}

static void test_session_add_user(void)
{
    struct agent_session s = {0};
    agent_session_add_user(&s, "hi there");

    EXPECT(s.n_items == 2);
    EXPECT(s.items[0].kind == ITEM_TURN_BOUNDARY);
    EXPECT(s.items[1].kind == ITEM_USER_MESSAGE);
    EXPECT_STR_EQ(s.items[1].text, "hi there");

    agent_session_add_boundary(&s);
    EXPECT(s.n_items == 3);
    EXPECT(s.items[2].kind == ITEM_TURN_BOUNDARY);

    agent_session_free(&s);
    EXPECT(s.items == NULL);
    EXPECT(s.n_items == 0);
}

static void feed_turn(struct turn *turn, struct stream_event event)
{
    turn_consume(turn, &event);
}

static void test_session_absorb_no_tool_call(void)
{
    struct agent_session s = {0};
    agent_session_add_user(&s, "go");

    struct turn t;
    turn_init(&t);
    feed_turn(&t, (struct stream_event){.kind = EV_TEXT_DELTA, .u.text_delta = {.text = "answer"}});
    feed_turn(&t, (struct stream_event){.kind = EV_DONE});

    struct agent_absorb_result absorbed = agent_session_absorb(&s, &t);
    turn_reset(&t);

    EXPECT(absorbed.items_from == 2);
    EXPECT(!absorbed.had_tool_call);
    EXPECT(s.n_items == 3);
    EXPECT(s.items[2].kind == ITEM_ASSISTANT_MESSAGE);
    EXPECT_STR_EQ(s.items[2].text, "answer");

    agent_session_free(&s);
}

static void test_session_absorb_with_tool_call(void)
{
    struct agent_session s = {0};

    struct turn t;
    turn_init(&t);
    feed_turn(&t, (struct stream_event){.kind = EV_TOOL_CALL_START,
                                        .u.tool_call_start = {.id = "c1", .name = "bash"}});
    feed_turn(&t, (struct stream_event){.kind = EV_TOOL_CALL_DELTA,
                                        .u.tool_call_delta = {.id = "c1", .args_delta = "{}"}});
    feed_turn(&t, (struct stream_event){.kind = EV_TOOL_CALL_END, .u.tool_call_end = {.id = "c1"}});
    feed_turn(&t, (struct stream_event){.kind = EV_DONE});

    struct agent_absorb_result absorbed = agent_session_absorb(&s, &t);
    turn_reset(&t);

    EXPECT(absorbed.items_from == 0);
    EXPECT(absorbed.had_tool_call);
    EXPECT(s.n_items == 1);
    EXPECT(s.items[0].kind == ITEM_TOOL_CALL);
    EXPECT_STR_EQ(s.items[0].tool_name, "bash");

    agent_session_free(&s);
}

static void test_session_context_snapshot(void)
{
    /* model/effort are owned (freed by agent_session_free), so seed
     * them with heap copies rather than string literals. */
    struct agent_session s = {
        .model = xstrdup("m1"),
        .effort = xstrdup("high"),
        .system_prompt = NULL,
        .tools = NULL,
        .n_tools = 0,
    };
    agent_session_add_user(&s, "go");

    struct context ctx = agent_session_context(&s);
    EXPECT(ctx.system_prompt == NULL);
    EXPECT(ctx.items == s.items);
    EXPECT(ctx.n_items == 2);
    EXPECT(ctx.tools == NULL);
    EXPECT(ctx.n_tools == 0);
    EXPECT_STR_EQ(ctx.effort, "high");

    agent_session_free(&s);
}

static struct stream_usage reported_usage(void)
{
    return (struct stream_usage){
        .input_tokens = 100,
        .output_tokens = 10,
        .cached_tokens = -1,
        .cache_write_tokens = -1,
        .cache_write_1h_tokens = -1,
        .cost = -1,
    };
}

/* Labels that merely repeat the wire id would bloat every session file for no reader benefit. */
static void test_turn_usage_provenance_omits_redundant_labels(void)
{
    struct agent_session session = {.provider_id = "llamacpp",
                                    .model = xstrdup("/models/qwen3.gguf"),
                                    .model_label = xstrdup("/models/qwen3.gguf")};
    struct provider provider = {.name = "llamacpp"};
    struct stream_usage usage = reported_usage();
    struct stream_response response = {.model = "/models/qwen3.gguf", .route = NULL};
    agent_session_add_turn_usage(&session, &provider, &usage, 1000, 200, &response,
                                 ITEM_ORIGIN_NONE);

    const struct turn_provenance *provenance = &session.items[0].usage->provenance;
    EXPECT(!provenance->provider_label);
    EXPECT(!provenance->model_label);
    EXPECT(!provenance->effort);
    EXPECT(!provenance->served_model);
    agent_session_free(&session);
}

static void test_turn_usage_provenance_records_distinct_identity(void)
{
    struct agent_session session = {.provider_id = "llamacpp",
                                    .model = xstrdup("/models/qwen3.gguf"),
                                    .model_label = xstrdup("qwen3"),
                                    .effort = xstrdup("high")};
    struct provider provider = {.name = "llama.cpp"};
    struct stream_usage usage = reported_usage();
    struct stream_response response = {
        .id = "gen-abc", .model = "deepseek/deepseek-v4", .route = "Wafer"};
    agent_session_add_turn_usage(&session, &provider, &usage, 1000, 200, &response,
                                 ITEM_ORIGIN_NONE);

    const struct turn_provenance *provenance = &session.items[0].usage->provenance;
    EXPECT_STR_EQ(provenance->provider_label, "llama.cpp");
    EXPECT_STR_EQ(provenance->model_label, "qwen3");
    EXPECT_STR_EQ(provenance->effort, "high");
    EXPECT_STR_EQ(provenance->served_model, "deepseek/deepseek-v4");
    EXPECT_STR_EQ(provenance->route, "Wafer");
    EXPECT_STR_EQ(provenance->response_id, "gen-abc");
    agent_session_free(&session);
}

/* Compaction usage records stand in for no single stream. */
static void test_turn_usage_provenance_without_response(void)
{
    struct agent_session session = {.provider_id = "openrouter", .model = xstrdup("m1")};
    struct provider provider = {.name = "openrouter"};
    struct stream_usage usage = reported_usage();
    agent_session_add_turn_usage(&session, &provider, &usage, 1000, 200, NULL, ITEM_ORIGIN_NONE);

    const struct turn_provenance *provenance = &session.items[0].usage->provenance;
    EXPECT(!provenance->served_model);
    EXPECT(!provenance->route);
    EXPECT(!provenance->response_id);
    agent_session_free(&session);
}

/* A killed tool's result arrives with interrupted provenance from dispatch; no second marker. */
static void test_mark_interrupt_skips_interrupted_result(void)
{
    struct agent_session session = {0};
    agent_session_append(&session,
                         (struct item){.kind = ITEM_TOOL_RESULT,
                                       .call_id = xstrdup("c1"),
                                       .output = xstrdup("partial output\n" INTERRUPT_MARKER),
                                       .origin = ITEM_ORIGIN_INTERRUPTED});
    struct stream_usage usage = reported_usage();
    agent_session_add_turn_usage(&session, NULL, &usage, 1000, 200, NULL, ITEM_ORIGIN_NONE);

    size_t before = session.n_items;
    agent_session_mark_interrupt(&session);
    EXPECT(session.n_items == before);
    EXPECT(agent_session_resume_tail(&session) == AGENT_RESUME_TAIL_MARKED);
    agent_session_free(&session);
}

/* Marker text inside ordinary output is not provenance: the interrupt is still recorded. */
static void test_mark_interrupt_ignores_marker_text(void)
{
    struct agent_session session = {0};
    agent_session_append(&session,
                         (struct item){.kind = ITEM_TOOL_RESULT,
                                       .call_id = xstrdup("c1"),
                                       .output = xstrdup("genuine output\n" INTERRUPT_MARKER)});

    agent_session_mark_interrupt(&session);
    EXPECT(session.n_items == 2);
    EXPECT(session.items[1].kind == ITEM_ASSISTANT_MESSAGE);
    EXPECT(session.items[1].origin == ITEM_ORIGIN_INTERRUPTED);
    agent_session_free(&session);
}

static void test_mark_interrupt_preserves_skipped_origin(void)
{
    struct agent_session session = {0};
    agent_session_append(&session, (struct item){.kind = ITEM_TOOL_RESULT,
                                                 .call_id = xstrdup("c1"),
                                                 .output = xstrdup(INTERRUPT_MARKER),
                                                 .origin = ITEM_ORIGIN_SKIPPED});

    size_t before = session.n_items;
    agent_session_mark_interrupt(&session);
    EXPECT(session.n_items == before);
    EXPECT(session.items[0].origin == ITEM_ORIGIN_SKIPPED);
    agent_session_free(&session);
}

static void test_mark_interrupt_marks_clean_result(void)
{
    struct agent_session session = {0};
    agent_session_append(&session, (struct item){.kind = ITEM_TOOL_RESULT,
                                                 .call_id = xstrdup("c2"),
                                                 .output = xstrdup("clean result")});
    struct stream_usage usage = reported_usage();
    agent_session_add_turn_usage(&session, NULL, &usage, 1000, 200, NULL, ITEM_ORIGIN_NONE);
    agent_session_mark_interrupt(&session);

    EXPECT(session.n_items == 3);
    EXPECT(session.items[2].kind == ITEM_ASSISTANT_MESSAGE);
    EXPECT_STR_EQ(session.items[2].text, INTERRUPT_MARKER);
    agent_session_free(&session);
}

static void test_mark_interrupt_empty_session(void)
{
    struct agent_session session = {0};
    agent_session_mark_interrupt(&session);
    EXPECT(session.n_items == 1);
    EXPECT(session.items[0].kind == ITEM_ASSISTANT_MESSAGE);
    agent_session_free(&session);
}

/* The classification follows the tail as the conversation evolves through an unanswered
 * prompt, a finished seam, an abort marker, and a continuation, skipping inert trailing
 * usage records and boundaries at every step. */
static void test_resume_tail_classification(void)
{
    struct agent_session session = {0};
    EXPECT(agent_session_resume_tail(&session) == AGENT_RESUME_TAIL_EMPTY);

    agent_session_add_user(&session, "hello");
    EXPECT(agent_session_resume_tail(&session) == AGENT_RESUME_TAIL_USER);

    agent_session_append(&session,
                         (struct item){.kind = ITEM_ASSISTANT_MESSAGE, .text = xstrdup("done")});
    struct stream_usage usage = reported_usage();
    agent_session_add_turn_usage(&session, NULL, &usage, 1000, 200, NULL, ITEM_ORIGIN_NONE);
    EXPECT(agent_session_resume_tail(&session) == AGENT_RESUME_TAIL_CLEAN);

    agent_session_append(&session, (struct item){.kind = ITEM_TOOL_RESULT,
                                                 .call_id = xstrdup("c1"),
                                                 .output = xstrdup(INTERRUPT_MARKER),
                                                 .origin = ITEM_ORIGIN_SKIPPED});
    agent_session_add_turn_usage(&session, NULL, &usage, 1000, 200, NULL, ITEM_ORIGIN_NONE);
    EXPECT(agent_session_resume_tail(&session) == AGENT_RESUME_TAIL_MARKED);

    /* A continuation that itself went unanswered re-sends rather than stacking another one. */
    agent_session_add_continuation(&session);
    EXPECT(agent_session_resume_tail(&session) == AGENT_RESUME_TAIL_USER);

    agent_session_append(&session, (struct item){.kind = ITEM_ASSISTANT_MESSAGE,
                                                 .text = xstrdup("cut short"),
                                                 .origin = ITEM_ORIGIN_INTERRUPTED});
    EXPECT(agent_session_resume_tail(&session) == AGENT_RESUME_TAIL_MARKED);

    /* A compaction seed is a synthetic user message but continues like a finished seam. */
    agent_session_append(&session, (struct item){.kind = ITEM_USER_MESSAGE,
                                                 .text = xstrdup("summary"),
                                                 .origin = ITEM_ORIGIN_COMPACT_SEED});
    EXPECT(agent_session_resume_tail(&session) == AGENT_RESUME_TAIL_CLEAN);

    agent_session_free(&session);
}

/* The newest reporting usage record wins, unreported ones are skipped, and a compaction seed
 * floors the scan: pre-compaction usage must not describe the summarized window. */
static void test_last_context_tokens(void)
{
    struct agent_session session = {0};
    EXPECT(agent_session_last_context_tokens(&session) == -1);

    agent_session_add_user(&session, "hello");
    struct stream_usage usage = reported_usage();
    agent_session_add_turn_usage(&session, NULL, &usage, 1000, 200, NULL, ITEM_ORIGIN_NONE);
    EXPECT(agent_session_last_context_tokens(&session) == 110);

    usage.input_tokens = 600;
    usage.output_tokens = 40;
    agent_session_add_turn_usage(&session, NULL, &usage, 1000, 200, NULL, ITEM_ORIGIN_NONE);
    EXPECT(agent_session_last_context_tokens(&session) == 640);

    struct stream_usage unreported = {-1, -1, -1, -1, -1, -1};
    agent_session_add_turn_usage(&session, NULL, &unreported, 1000, 200, NULL, ITEM_ORIGIN_NONE);
    EXPECT(agent_session_last_context_tokens(&session) == 640);

    /* Production order: the accepted summarization usage record follows the seed and reports the
     * summarized request, so the fresh window still has no snapshot. */
    agent_session_append(&session, (struct item){.kind = ITEM_USER_MESSAGE,
                                                 .text = xstrdup("summary"),
                                                 .origin = ITEM_ORIGIN_COMPACT_SEED});
    usage.input_tokens = 900;
    usage.output_tokens = 100;
    agent_session_add_turn_usage(&session, NULL, &usage, 1000, 200, NULL, ITEM_ORIGIN_NONE);
    EXPECT(agent_session_last_context_tokens(&session) == -1);

    /* A continued turn's usage record after the seed is the window snapshot again. */
    agent_session_add_boundary(&session);
    agent_session_append(&session,
                         (struct item){.kind = ITEM_ASSISTANT_MESSAGE, .text = xstrdup("onward")});
    usage.input_tokens = 120;
    usage.output_tokens = 30;
    agent_session_add_turn_usage(&session, NULL, &usage, 1000, 200, NULL, ITEM_ORIGIN_NONE);
    EXPECT(agent_session_last_context_tokens(&session) == 150);

    /* A compaction that produced no seed still left its usage records; they describe the summary
     * request, so the agent turn before them stays the snapshot. */
    usage.input_tokens = 5000;
    usage.output_tokens = 10;
    agent_session_add_turn_usage(&session, NULL, &usage, 1000, 200, NULL, ITEM_ORIGIN_COMPACTION);
    EXPECT(agent_session_last_context_tokens(&session) == 150);

    agent_session_free(&session);
}

/* The limit comes from the same record as the window use, so a later record without token
 * counts cannot pair its limit with an earlier record's tokens. */
static void test_last_context_limit(void)
{
    struct agent_session session = {0};
    EXPECT(agent_session_last_context_limit(&session) == -1);

    agent_session_add_user(&session, "hello");
    struct stream_usage usage = reported_usage();
    agent_session_add_turn_usage(&session, NULL, &usage, 1000, 200, NULL, ITEM_ORIGIN_NONE);
    EXPECT(agent_session_last_context_limit(&session) == -1);
    session.items[session.n_items - 1].usage->context_limit = 128000;
    EXPECT(agent_session_last_context_limit(&session) == 128000);

    struct stream_usage unreported = {-1, -1, -1, -1, -1, -1};
    agent_session_add_turn_usage(&session, NULL, &unreported, 1000, 200, NULL, ITEM_ORIGIN_NONE);
    session.items[session.n_items - 1].usage->context_limit = 64000;
    EXPECT(agent_session_last_context_limit(&session) == 128000);

    agent_session_free(&session);
}

static void append_tool_turn(struct agent_session *session, const char *call_id, const char *output)
{
    agent_session_append(session, (struct item){.kind = ITEM_TOOL_CALL,
                                                .call_id = xstrdup(call_id),
                                                .tool_name = xstrdup("read"),
                                                .tool_arguments_json = xstrdup("{}")});
    agent_session_append(session, (struct item){.kind = ITEM_TOOL_RESULT,
                                                .call_id = xstrdup(call_id),
                                                .output = xstrdup(output)});
    struct stream_usage usage = reported_usage();
    agent_session_add_turn_usage(session, NULL, &usage, 1000, 200, NULL, ITEM_ORIGIN_NONE);
}

/* The newest usage record's total plus what its request could not include: the results of the
 * calls it returned, recorded before the usage record, and everything after it. Results of
 * earlier turns were input to that request and are not counted again. */
static void test_context_estimate(void)
{
    struct agent_session session = {0};
    agent_session_add_user(&session, "hello");
    EXPECT(agent_session_context_estimate(&session) == -1);

    append_tool_turn(&session, "c1", "earlier result, already sent as input");
    agent_session_add_boundary(&session);
    append_tool_turn(&session, "c2", "0123456789abcdefghij"); /* 20 bytes */
    EXPECT(agent_session_last_context_tokens(&session) == 110);
    EXPECT(agent_session_context_estimate(&session) == 115);

    agent_session_append(&session, (struct item){.kind = ITEM_USER_MESSAGE,
                                                 .text = xstrdup("12345678"),
                                                 .origin = ITEM_ORIGIN_TASK_NOTE});
    EXPECT(agent_session_context_estimate(&session) == 117);

    agent_session_free(&session);
}

/* A new configuration or conversation lets automatic compaction retry. */
static void test_compact_failures_clear(void)
{
    unsetenv("HAX_MODEL");
    setenv("HAX_SYSTEM_PROMPT", "", 1);
    struct provider provider = {.name = "test"};
    struct hax_opts opts = {0};
    struct agent_session session;
    agent_session_init(&session, &provider, &opts);

    session.compact_failures = 3;
    agent_session_reconfigure(&session, &provider);
    EXPECT(session.compact_failures == 0);

    session.compact_failures = 3;
    agent_session_reset(&session);
    EXPECT(session.compact_failures == 0);

    agent_session_free(&session);
    unsetenv("HAX_SYSTEM_PROMPT");
}

/* Binding a record reads what its tail owes the run and reopens its file only when recording. */
/* The refresh starts while the resumed prompt waits rather than at the first send. */
static void test_prepare_resumed_starts_catalog_refresh(void)
{
    struct loopback server = {0};
    loopback_reply_ok(&server, 0, "{}");
    int port = loopback_start(&server);
    EXPECT(port > 0);
    setenv("XDG_CACHE_HOME", t_tempdir(), 1);
    char *url = xasprintf("http://127.0.0.1:%d/api.json", port);
    setenv("HAX_CATALOG_URL", url, 1);
    free(url);
    setenv("HAX_NO_SESSION", "1", 1);
    struct provider provider = {.name = "test", .catalog_id = "test"};
    struct session_meta recorded = {.provider = "test", .model = "model"};
    struct agent_session session = {0};
    session.model = xstrdup("model");
    agent_session_add_user(&session, "hello");

    struct agent_resumed resumed;
    agent_session_prepare_resumed(&session, &provider, "/nonexistent/session.jsonl", &recorded,
                                  NULL, &resumed);
    const struct timespec poll_interval = {.tv_nsec = 10000000};
    for (int i = 0; i < 300 && !atomic_load(&server.served); i++)
        nanosleep(&poll_interval, NULL);
    EXPECT(atomic_load(&server.served) == 1);

    catalog_shutdown();
    loopback_stop(&server);
    agent_session_free(&session);
    unsetenv("HAX_NO_SESSION");
    unsetenv("HAX_CATALOG_URL");
}

/* Binding a record reads only what it recorded, so a model probe still in flight does not hold up
 * the replay. */
static void test_prepare_resumed_skips_metadata_wait(void)
{
    struct loopback server = {.hold = 1};
    loopback_reply_ok(&server, 0, "{}");
    probe_fixture_port = loopback_start(&server);
    EXPECT(probe_fixture_port > 0);
    struct provider provider = {.name = "test", .probe_model = probe_fixture_hook};
    struct session_meta recorded = {.provider = "test", .model = "model"};
    struct agent_session session = {0};
    session.model = xstrdup("model");
    setenv("HAX_NO_SESSION", "1", 1);
    agent_session_add_user(&session, "hello");
    struct stream_usage usage = reported_usage();
    agent_session_add_turn_usage(&session, NULL, &usage, 1000, 200, NULL, ITEM_ORIGIN_NONE);
    model_meta_refresh(&provider, session.model);

    struct agent_resumed resumed;
    long started_ms = monotonic_ms();
    agent_session_prepare_resumed(&session, &provider, "/nonexistent/session.jsonl", &recorded,
                                  NULL, &resumed);
    EXPECT(monotonic_ms() - started_ms < 1000);

    unsetenv("HAX_NO_SESSION");
    agent_session_free(&session);
    loopback_release(&server);
    model_meta_wait(&provider, NULL, NULL);
    model_meta_release(&provider);
    loopback_stop(&server);
}

static void test_prepare_resumed(void)
{
    struct provider mock = {.name = "mock"};
    struct session_meta recorded = {.provider = "mock", .model = "mock-model"};
    struct agent_session session = {0};
    session.model = xstrdup("mock-model");
    unsetenv("HAX_PROVIDER");
    setenv("HAX_NO_SESSION", "1", 1);

    struct agent_resumed resumed;
    agent_session_add_user(&session, "hello");
    agent_session_prepare_resumed(&session, &mock, "/nonexistent/session.jsonl", &recorded, NULL,
                                  &resumed);
    EXPECT(resumed.session_log == NULL);
    EXPECT(resumed.tail == AGENT_RESUME_TAIL_USER);

    agent_session_append(&session,
                         (struct item){.kind = ITEM_ASSISTANT_MESSAGE, .text = xstrdup("done")});
    struct stream_usage usage = reported_usage();
    agent_session_add_turn_usage(&session, NULL, &usage, 1000, 200, NULL, ITEM_ORIGIN_NONE);
    agent_session_prepare_resumed(&session, &mock, "/nonexistent/session.jsonl", &recorded, NULL,
                                  &resumed);
    EXPECT(resumed.tail == AGENT_RESUME_TAIL_CLEAN);

    /* Recording on: the record's own file is reopened for appending. */
    setenv("HAX_NO_SESSION", "0", 1);
    char *dir = t_tempdir();
    char *path = xasprintf("%s/session.jsonl", dir);
    /* Append never creates a file: a removed session must not come back headerless. */
    FILE *file = fopen(path, "w");
    EXPECT(file != NULL);
    if (file)
        fclose(file);
    agent_session_prepare_resumed(&session, &mock, path, &recorded, NULL, &resumed);
    EXPECT(resumed.session_log != NULL);
    session_log_close(resumed.session_log);
    free(path);

    unsetenv("HAX_NO_SESSION");
    agent_session_free(&session);
}

int main(void)
{
    /* First: the catalog refresh starts at most once per process. */
    test_prepare_resumed_starts_catalog_refresh();
    test_session_append();
    test_last_response_skips_empty_messages();
    test_continue_marker_is_not_a_user_turn();
    test_find_tool();
    test_set_tools_replaces_and_restores();
    test_build_system_prompt_raw();
    test_build_system_prompt_explicit_empty();
    test_build_system_prompt_none_sentinel();
    test_build_system_prompt_append();
    test_build_system_prompt_from_file();
    test_build_system_prompt_custom_no_suffix();
    test_build_system_prompt_default_no_suffix();
    test_build_system_prompt_with_suffix();
    test_resolve_effort();
    test_resync_effort_follows_late_metadata();
    test_resync_effort_stages_log_selection();
    test_recording_enabled();
    test_session_init_model_label();
    test_session_init_raw();
    test_session_init_missing_model();
    test_session_init_missing_provider();
    test_session_add_user();
    test_session_absorb_no_tool_call();
    test_session_absorb_with_tool_call();
    test_session_context_snapshot();
    test_turn_usage_provenance_omits_redundant_labels();
    test_turn_usage_provenance_records_distinct_identity();
    test_turn_usage_provenance_without_response();
    test_mark_interrupt_skips_interrupted_result();
    test_mark_interrupt_ignores_marker_text();
    test_mark_interrupt_preserves_skipped_origin();
    test_mark_interrupt_marks_clean_result();
    test_mark_interrupt_empty_session();
    test_resume_tail_classification();
    test_last_context_tokens();
    test_last_context_limit();
    test_context_estimate();
    test_compact_failures_clear();
    test_prepare_resumed();
    test_prepare_resumed_skips_metadata_wait();
    T_REPORT();
}
