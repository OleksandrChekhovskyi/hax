/* SPDX-License-Identifier: MIT */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "agent.h"
#include "agent_core.h"
#include "compact.h"
#include "config.h"
#include "diag.h"
#include "effort.h"
#include "harness.h"
#include "loopback.h"
#include "model_meta.h"
#include "provider.h"
#include "select.h"
#include "xalloc.h"
#include "render/render_ctx.h"
#include "terminal/picker.h"
#include "text/completion.h"
#include "transport/http.h"

/* Doubles for the REPL operations select.c requests. */
static int g_apply_calls;
static int g_apply_replace_model;
static struct provider *g_applied_provider;
static enum apply_announce g_apply_announce;

static void record_apply(struct agent_state *state, struct provider *provider,
                         enum apply_announce announce)
{
    g_apply_announce = announce;
    g_apply_calls++;
    g_applied_provider = provider;
    if (g_apply_replace_model) {
        free(state->session->model);
        state->session->model = xstrdup(config_str("model"));
    }
}
static void ignore_display_refresh(struct agent_state *state)
{
    (void)state;
}

static const struct agent_ops OPS = {
    .apply_settings = record_apply,
    .display_refresh = ignore_display_refresh,
};

/* Scripted picker: each call selects the row whose label matches the next
 * entry (NULL or past the end = cancel). One script drives both the outer
 * config list and the inner choice list, in call order. */
static const char *g_picks[4];
static int g_pick_count;
static int g_pick_index;
static char g_picked_detail[256];
static char g_picked_description[256];
static int g_picker_calls;
static char g_offered_labels[512]; /* the last picker's labels, each followed by '\n' */

static long scripted_picker(const struct picker_opts *options)
{
    g_picker_calls++;
    g_offered_labels[0] = '\0';
    for (size_t i = 0; i < options->item_count; i++) {
        size_t used = strlen(g_offered_labels);
        snprintf(g_offered_labels + used, sizeof(g_offered_labels) - used, "%s\n",
                 options->items[i].label);
    }
    if (g_pick_index >= g_pick_count || !g_picks[g_pick_index])
        return -1;
    const char *label = g_picks[g_pick_index++];
    for (size_t i = 0; i < options->item_count; i++) {
        if (!options->items[i].label || strcmp(options->items[i].label, label) != 0)
            continue;
        snprintf(g_picked_detail, sizeof(g_picked_detail), "%s",
                 options->items[i].detail ? options->items[i].detail : "");
        snprintf(g_picked_description, sizeof(g_picked_description), "%s",
                 options->items[i].description ? options->items[i].description : "");
        return (long)i;
    }
    return -1;
}

static void script_picks(const char *a, const char *b)
{
    g_picks[0] = a;
    g_picks[1] = b;
    g_pick_count = (a ? 1 : 0) + (b ? 1 : 0);
    g_pick_index = 0;
    g_picked_detail[0] = '\0';
    g_picked_description[0] = '\0';
}

/* Fresh tiers and no stray env for the keys under test. */
static void reset(void)
{
    config_free();
    const char *vars[] = {"HAX_MARKDOWN",      "HAX_THEME",    "HAX_SORT_MODELS",
                          "HAX_DISPLAY_WIDTH", "HAX_PROVIDER", "HAX_MODEL",
                          "HAX_EFFORT",        "HAX_PRESET",   "HAX_OPENAI_BASE_URL"};
    for (size_t i = 0; i < sizeof(vars) / sizeof(vars[0]); i++)
        unsetenv(vars[i]);
    script_picks(NULL, NULL);
    g_apply_calls = 0;
    g_apply_replace_model = 0;
    g_applied_provider = NULL;
    g_apply_announce = APPLY_SILENT;
    g_picker_calls = 0;
}

static struct render_ctx g_render;
static struct agent_session g_session;
static struct agent_state g_state;

static struct agent_state *fresh_state(void)
{
    memset(&g_render, 0, sizeof g_render);
    memset(&g_session, 0, sizeof g_session);
    memset(&g_state, 0, sizeof g_state);
    g_state.ops = &OPS;
    g_state.render = &g_render;
    g_state.session = &g_session;
    return &g_state;
}

/* Run select_config, returning everything it printed (caller frees). */
static char *run(struct agent_state *state, const char *arg)
{
    fflush(stdout);
    int saved = dup(STDOUT_FILENO);
    EXPECT(saved >= 0);
    FILE *tmp = tmpfile();
    EXPECT(tmp != NULL);
    EXPECT(dup2(fileno(tmp), STDOUT_FILENO) >= 0);

    select_config(state, arg);

    fflush(stdout);
    EXPECT(dup2(saved, STDOUT_FILENO) >= 0);
    close(saved);

    fseek(tmp, 0, SEEK_END);
    long sz = ftell(tmp);
    rewind(tmp);
    char *buf = xmalloc((size_t)sz + 1);
    size_t got = fread(buf, 1, (size_t)sz, tmp);
    buf[got] = '\0';
    fclose(tmp);
    return buf;
}

static void test_unknown_setting(void)
{
    reset();
    struct agent_state *state = fresh_state();
    char *out = run(state, "nonesuch value");
    EXPECT(strstr(out, "unknown setting") != NULL);
    free(out);
}

static void test_readonly_paths(void)
{
    reset();
    struct agent_state *state = fresh_state();
    /* A setting with a dedicated command points at it. */
    char *out = run(state, "provider mock");
    EXPECT(strstr(out, "/provider") != NULL);
    EXPECT_STR_EQ(config_source("provider"), "default"); /* not committed */
    free(out);

    /* One without falls back to its env var. */
    out = run(state, "providers.openai-compatible.base_url http://x");
    EXPECT(strstr(out, "HAX_OPENAI_BASE_URL") != NULL);
    free(out);
}

static void test_set_and_default(void)
{
    reset();
    struct agent_state *state = fresh_state();
    char *out = run(state, "markdown off");
    EXPECT_STR_EQ(config_source("markdown"), "run");
    EXPECT(config_bool("markdown") == 0);
    EXPECT(strstr(out, "markdown = off") != NULL);
    EXPECT(strstr(out, "run") != NULL);
    free(out);

    /* "default" clears the override so lower tiers resolve again. */
    out = run(state, "markdown default");
    EXPECT_STR_EQ(config_source("markdown"), "default");
    EXPECT(config_bool("markdown") == 1); /* registry default */
    free(out);
}

/* Turning automatic compaction back on, or changing what decides when it runs, must not leave it
 * stopped by failures from before the change. */
static void test_setting_change_rearms_compaction(void)
{
    reset();
    struct agent_state *state = fresh_state();
    state->session->compact_failures = COMPACT_MAX_AUTO_FAILURES;
    free(run(state, "compact.auto off"));
    free(run(state, "compact.auto on"));
    EXPECT(state->session->compact_failures == 0);
    config_set_override("compact.auto", NULL);
}

static void test_invalid_value(void)
{
    reset();
    struct agent_state *state = fresh_state();
    char *out = run(state, "markdown banana");
    EXPECT(strstr(out, "invalid value") != NULL);
    EXPECT_STR_EQ(config_source("markdown"), "default"); /* rejected, not stored */
    free(out);
}

static void test_canonicalization(void)
{
    reset();
    struct agent_state *state = fresh_state();
    /* A strict enum stores its canonical spelling, not the typed case. */
    char *out = run(state, "theme LIGHT");
    EXPECT_STR_EQ(config_str("theme"), "light");
    EXPECT(strstr(out, "theme = light") != NULL);
    free(out);
}

static void test_tristate_alias_normalizes(void)
{
    reset();
    struct agent_state *state = fresh_state();
    /* Tri-state accepts a bool alias and the display normalizes it to on/off. */
    char *out = run(state, "sort_models 1");
    EXPECT(config_bool_or("sort_models", 0) == 1);
    EXPECT(strstr(out, "sort_models = on") != NULL);
    free(out);
}

static void test_show_current(void)
{
    reset();
    struct agent_state *state = fresh_state();
    /* No value: a runtime setting shows its current value (no error). */
    char *out = run(state, "markdown");
    EXPECT(strstr(out, "markdown = ") != NULL);
    EXPECT(strstr(out, "invalid") == NULL);
    free(out);
}

static void test_picker_preseeds_mixed_value(void)
{
    reset();
    struct agent_state *state = fresh_state();

    /* An existing typed value is preserved when handing off from the choice
     * picker to the editor. */
    config_set_override("display_width", "120");
    script_picks("display_width", "exact value...");
    char *out = run(state, NULL);
    EXPECT_STR_EQ(g_picked_detail, "");
    EXPECT_STR_EQ(g_picked_description, "Enter an exact value such as 100");
    EXPECT_STR_EQ(state->pending_preseed, "/config display_width 120");
    free(state->pending_preseed);
    state->pending_preseed = NULL;
    free(out);

    /* A symbolic current value uses the registry's concrete example. */
    reset();
    state = fresh_state();
    script_picks("display_width", "exact value...");
    out = run(state, NULL);
    EXPECT_STR_EQ(state->pending_preseed, "/config display_width 100");
    free(state->pending_preseed);
    state->pending_preseed = NULL;
    free(out);
}

static void test_picker_commits_choice(void)
{
    reset();
    struct agent_state *state = fresh_state();
    /* Outer list picks the setting, inner list picks the value. */
    script_picks("markdown", "off");
    char *out = run(state, NULL);
    EXPECT_STR_EQ(config_source("markdown"), "run");
    EXPECT(config_bool("markdown") == 0);
    free(out);

    reset();
    state = fresh_state();
    config_set_override("markdown", "off");
    script_picks("markdown", "default");
    out = run(state, NULL);
    EXPECT_STR_EQ(g_picked_detail, "");
    EXPECT_STR_EQ(g_picked_description, "Clear the runtime override and use the environment, saved "
                                        "configuration, or built-in default");
    EXPECT_STR_EQ(config_source("markdown"), "default");
    free(out);

    reset();
    state = fresh_state();
    script_picks("display_width", "terminal");
    out = run(state, NULL);
    EXPECT_STR_EQ(config_str("display_width"), "terminal");
    free(out);
}

static size_t test_list_efforts(struct provider *provider, const char *const **efforts)
{
    (void)provider;
    static const char *const levels[] = {"low", "high"};
    *efforts = levels;
    return sizeof(levels) / sizeof(levels[0]);
}

static int test_list_models(struct provider *provider, struct model_info **models,
                            size_t *model_count, char **error, http_tick_cb tick, void *tick_user)
{
    (void)provider;
    (void)error;
    (void)tick;
    (void)tick_user;
    *model_count = 2;
    *models = xcalloc(*model_count, sizeof(**models));
    model_info_init(&(*models)[0]);
    model_info_init(&(*models)[1]);
    (*models)[0].id = xstrdup("old");
    (*models)[0].context = 100000;
    (*models)[1].id = xstrdup("new");
    (*models)[1].context = 200000;
    return 0;
}

static void test_effort_persists_after_reconfiguration(void)
{
    reset();
    setenv("XDG_STATE_HOME", t_tempdir(), 1);
    struct agent_state *state = fresh_state();
    struct agent_session session = {.model = xstrdup("model"), .effort = xstrdup("low")};
    struct provider provider = {.name = "test", .list_efforts = test_list_efforts};
    state->session = &session;
    state->provider = &provider;
    config_set_override("provider", "test");
    config_set_override("model", "model");
    config_set_override("effort", "low");
    config_set_override("preset", "work");
    script_picks("high", NULL);
    g_apply_replace_model = 1;

    select_effort(state, NULL);

    EXPECT(g_apply_calls == 1);
    EXPECT(g_apply_announce == APPLY_BANNER_WHEN_EMPTY);
    EXPECT_STR_EQ(config_str("effort"), "high");

    config_free();
    config_init();
    EXPECT_STR_EQ(config_str("provider"), "test");
    EXPECT_STR_EQ(config_str("model"), "model");
    EXPECT_STR_EQ(config_str("effort"), "high");
    EXPECT(config_str("preset") == NULL);

    free(session.model);
    free(session.effort);
    config_free();
    unsetenv("XDG_STATE_HOME");
}

static void test_effort_argument_applies_without_picker(void)
{
    reset();
    setenv("XDG_STATE_HOME", t_tempdir(), 1);
    struct agent_state *state = fresh_state();
    struct agent_session session = {.model = "model", .effort = "low"};
    struct provider provider = {.name = "test", .list_efforts = test_list_efforts};
    state->session = &session;
    state->provider = &provider;
    config_set_override("provider", "test");
    config_set_override("effort", "low");

    select_effort(state, "high");
    EXPECT(g_apply_calls == 1);
    EXPECT(g_apply_announce == APPLY_SWITCH_LINE);
    EXPECT_STR_EQ(config_str("effort"), "high");

    select_effort(state, "default");
    EXPECT(g_apply_calls == 2);
    EXPECT(config_str("effort") == NULL);

    /* A level the model does not offer changes nothing. */
    select_effort(state, "max");
    EXPECT(g_apply_calls == 2);
    EXPECT(config_str("effort") == NULL);
    EXPECT(g_picker_calls == 0);

    config_free();
    unsetenv("XDG_STATE_HOME");
}

static void test_effort_default_clears_without_levels(void)
{
    reset();
    setenv("XDG_STATE_HOME", t_tempdir(), 1);
    struct agent_state *state = fresh_state();
    struct agent_session session = {.model = "plain"};
    struct provider provider = {.name = "test"};
    state->session = &session;
    state->provider = &provider;
    config_set_override("provider", "test");
    config_set_override("effort", "high");

    select_effort(state, "high");
    EXPECT(g_apply_calls == 0);

    select_effort(state, "default");
    EXPECT(g_apply_calls == 1);
    EXPECT(config_str("effort") == NULL);

    config_free();
    unsetenv("XDG_STATE_HOME");
}

static void test_effort_choices_follow_live_model(void)
{
    reset();
    struct agent_state *state = fresh_state();
    struct agent_session session = {.model = "model"};
    struct provider provider = {.name = "test", .list_efforts = test_list_efforts};
    state->session = &session;
    struct completion choices = {0};

    select_effort_choices(state, &choices);
    EXPECT(choices.count == 0);

    state->provider = &provider;
    select_effort_choices(state, &choices);
    EXPECT(choices.count == 3);
    if (choices.count == 3) {
        EXPECT_STR_EQ(choices.candidates[0], "low");
        EXPECT_STR_EQ(choices.candidates[1], "high");
        EXPECT_STR_EQ(choices.candidates[2], "default");
    }
    completion_free(&choices);

    /* Default also clears a request carried over to a model without levels. */
    provider.list_efforts = NULL;
    select_effort_choices(state, &choices);
    EXPECT(choices.count == 1);
    if (choices.count == 1)
        EXPECT_STR_EQ(choices.candidates[0], "default");
    completion_free(&choices);
    model_meta_release(&provider);
}

/* The model picker's listing is what /model completion offers, in the picker's order. */
static void test_model_choices_come_from_listing(void)
{
    reset();
    struct agent_state *state = fresh_state();
    struct agent_session session = {.model = "old"};
    struct provider provider = {.name = "test", .list_models = test_list_models};
    state->session = &session;
    struct completion choices = {0};

    select_model_choices(state, &choices);
    EXPECT(choices.count == 0);

    state->provider = &provider;
    select_model(state, NULL); /* the scripted picker cancels */
    select_model_choices(state, &choices);
    EXPECT(choices.count == 2);
    if (choices.count == 2)
        EXPECT(strcmp(choices.candidates[0], "new") == 0 &&
               strcmp(choices.candidates[1], "old") == 0);
    EXPECT(choices.separator == '/');
    completion_free(&choices);

    const char *const listed[] = {"gpt-5-mini", "gpt-5", "gpt-5.1", NULL};
    const char *const sorted[] = {"gpt-5.1", "gpt-5", "gpt-5-mini", NULL};
    model_meta_store_ids(&provider, listed);
    select_model_choices(state, &choices);
    EXPECT(choices.count == 3);
    for (size_t i = 0; i < choices.count && sorted[i]; i++)
        EXPECT_STR_EQ(choices.candidates[i], sorted[i]);
    completion_free(&choices);

    /* A provider that keeps its listing order keeps it here too. */
    provider.keep_model_order = 1;
    select_model_choices(state, &choices);
    EXPECT(choices.count == 3 && strcmp(choices.candidates[0], "gpt-5-mini") == 0);
    completion_free(&choices);
    model_meta_release(&provider);
}

static void test_provider_choices_list_sorted_ids(void)
{
    reset();
    struct completion choices = {0};
    select_provider_choices(&choices);
    int has_deepseek = 0;
    int has_compat = 0;
    for (size_t i = 0; i < choices.count; i++) {
        has_deepseek |= strcmp(choices.candidates[i], "deepseek") == 0;
        has_compat |= strcmp(choices.candidates[i], "openai-compatible") == 0;
        if (i > 0)
            EXPECT(strcmp(choices.candidates[i - 1], choices.candidates[i]) < 0);
    }
    EXPECT(has_deepseek);
    EXPECT(!has_compat); /* not offered without a base URL */
    completion_free(&choices);
}

static void test_provider_picker_skips_unoffered(void)
{
    reset();
    setenv("XDG_STATE_HOME", t_tempdir(), 1);
    /* A closed port fails the local servers' availability probes fast. */
    config_set_override("providers.llamacpp.base_url", "http://127.0.0.1:1/v1");
    config_set_override("providers.ollama.base_url", "http://127.0.0.1:1/v1");
    struct agent_state *state = fresh_state();

    select_provider(state, NULL);

    EXPECT(g_picker_calls == 1);
    EXPECT(strstr(g_offered_labels, "deepseek\n") != NULL);
    EXPECT(strstr(g_offered_labels, "openai-compatible\n") == NULL);
    config_free();
    unsetenv("XDG_STATE_HOME");
}

static void expect_choices(const struct completion *choices, const char *const *expected)
{
    size_t expected_count = 0;
    while (expected[expected_count])
        expected_count++;
    EXPECT(choices->count == expected_count);
    for (size_t i = 0; i < choices->count && i < expected_count; i++)
        EXPECT_STR_EQ(choices->candidates[i], expected[i]);
}

/* Keys follow the /config picker: registry order, without provider blocks. */
static void test_config_key_choices_follow_picker(void)
{
    struct completion choices = {0};
    select_config_key_choices(&choices);
    EXPECT(choices.separator == '.');
    EXPECT(choices.count > 0 && strcmp(choices.candidates[0], "preset") == 0);
    int has_dotted = 0;
    for (size_t i = 0; i < choices.count; i++) {
        has_dotted |= strcmp(choices.candidates[i], "compact.auto") == 0;
        EXPECT(strncmp(choices.candidates[i], "providers.", strlen("providers.")) != 0);
    }
    EXPECT(has_dotted);
    completion_free(&choices);
}

static void test_config_value_choices_follow_setting(void)
{
    struct completion choices = {0};
    select_config_value_choices("theme", &choices);
    expect_choices(&choices,
                   (const char *const[]){"auto", "dark", "light", "ansi", "off", "default", NULL});
    completion_free(&choices);

    /* Symbolic values of a numeric setting complete; numbers are left to the user. */
    select_config_value_choices("display_width", &choices);
    expect_choices(&choices, (const char *const[]){"auto", "terminal", "default", NULL});
    completion_free(&choices);

    select_config_value_choices("context_limit", &choices);
    expect_choices(&choices, (const char *const[]){"default", NULL});
    completion_free(&choices);

    select_config_value_choices("catalog.url", &choices);
    EXPECT(choices.count == 0);
    select_config_value_choices("zzz", &choices);
    EXPECT(choices.count == 0);
    completion_free(&choices);
}

static void test_tint_choices_list_tints(void)
{
    struct completion choices = {0};
    select_tint_choices(&choices);
    expect_choices(&choices, (const char *const[]){"teal", "violet", "rose", "sage", NULL});
    completion_free(&choices);
}

static int g_probe_port;

static void parse_low_only(const char *body, const char *model, struct model_info *out)
{
    (void)body;
    (void)model;
    effort_set_add(&out->efforts, "low");
}

static int probe_low_only(struct provider *provider, const char *model, struct model_probe *probe)
{
    (void)provider;
    (void)model;
    probe->url = xasprintf("http://127.0.0.1:%d/probe", g_probe_port);
    probe->timeout_s = 5;
    probe->parse = parse_low_only;
    return 0;
}

static void test_effort_argument_waits_for_model_probe(void)
{
    reset();
    setenv("XDG_STATE_HOME", t_tempdir(), 1);
    struct loopback server = {.delay_ms = 300};
    loopback_reply_ok(&server, 0, "{}");
    g_probe_port = loopback_start(&server);
    EXPECT(g_probe_port > 0);
    struct agent_state *state = fresh_state();
    struct agent_session session = {.model = xstrdup("old")};
    struct provider provider = {
        .name = "test",
        .list_efforts = test_list_efforts,
        .probe_model = probe_low_only,
    };
    state->session = &session;
    state->provider = &provider;
    config_set_override("provider", "test");
    g_apply_replace_model = 1;

    /* The provider offers high, but the model's still-pending probe reports only low. */
    select_model(state, "probed");
    select_effort(state, "high");
    EXPECT(g_apply_calls == 1);
    EXPECT(config_str("effort") == NULL);

    model_meta_release(&provider);
    loopback_stop(&server);
    free(session.model);
    config_free();
    unsetenv("XDG_STATE_HOME");
}

static void test_model_argument_carries_requested_effort(void)
{
    reset();
    setenv("XDG_STATE_HOME", t_tempdir(), 1);
    struct agent_state *state = fresh_state();
    struct agent_session session = {.model = "old", .effort = "high"};
    struct provider provider = {
        .name = "test",
        .model_discovered = 1,
        .list_models = test_list_models,
        .list_efforts = test_list_efforts,
    };
    state->session = &session;
    state->provider = &provider;
    config_set_override("provider", "test");
    config_set_override("model", "old");
    config_set_override("effort", "high");
    config_set_override("preset", "work");

    select_model(state, "typed-model");

    EXPECT(g_apply_calls == 1);
    EXPECT(g_apply_announce == APPLY_SWITCH_LINE);
    EXPECT(g_picker_calls == 0);
    EXPECT_STR_EQ(config_str("model"), "typed-model");
    EXPECT_STR_EQ(config_str("effort"), "high");
    const char *preset = config_str("preset");
    EXPECT(!preset || !*preset);
    EXPECT(provider.model_discovered == 0);

    model_meta_release(&provider);
    config_free();
    unsetenv("XDG_STATE_HOME");
}

static void test_provider_argument_switches_without_picker(void)
{
    reset();
    setenv("XDG_STATE_HOME", t_tempdir(), 1);
    struct agent_state *state = fresh_state();
    struct agent_session session = {.model = "model", .effort = "low"};
    struct provider live = {.name = "test", .id = "test"};
    state->session = &session;
    state->provider = &live;
    config_set_override("provider", "test");
    config_set_override("model", "model");
    config_set_override("effort", "low");

    select_provider(state, "nonesuch");
    select_provider(state, "test");
    config_set_override("providers.llamacpp.base_url", "http://127.0.0.1:1/v1");
    select_provider(state, "llamacpp");
    EXPECT(g_apply_calls == 0);
    EXPECT_STR_EQ(config_str("provider"), "test");

    select_provider(state, "mock");

    EXPECT(g_apply_calls == 1);
    EXPECT(g_apply_announce == APPLY_SWITCH_LINE);
    EXPECT(g_picker_calls == 0);
    EXPECT_STR_EQ(config_str("provider"), "mock");
    EXPECT(config_str("model") == NULL);
    EXPECT(config_str("effort") == NULL);
    EXPECT(g_applied_provider != NULL && g_applied_provider != &live);
    if (g_applied_provider && g_applied_provider != &live)
        g_applied_provider->destroy(g_applied_provider);

    /* A provider without a default model still switches; /model chooses one afterwards. */
    setenv("DEEPSEEK_API_KEY", "test-key", 1);
    g_applied_provider = NULL;
    select_provider(state, "deepseek");
    EXPECT(g_apply_calls == 2);
    EXPECT_STR_EQ(config_str("provider"), "deepseek");
    EXPECT(config_str("model") == NULL);
    if (g_applied_provider)
        g_applied_provider->destroy(g_applied_provider);
    unsetenv("DEEPSEEK_API_KEY");

    config_free();
    unsetenv("XDG_STATE_HOME");
}

static void test_provider_argument_keeps_discovered_model(void)
{
    reset();
    setenv("XDG_STATE_HOME", t_tempdir(), 1);
    const char *models = "{\"data\": [{\"id\": \"served.gguf\"}]}";
    struct loopback server = {.n_requests = 2}; /* availability, then discovery */
    loopback_reply_ok(&server, 0, models);
    loopback_reply_ok(&server, 1, models);
    int port = loopback_start(&server);
    EXPECT(port > 0);
    char *base_url = xasprintf("http://127.0.0.1:%d/v1", port);
    struct agent_state *state = fresh_state();
    struct agent_session session = {.model = "model"};
    struct provider live = {.name = "test", .id = "test"};
    state->session = &session;
    state->provider = &live;
    config_set_override("providers.llamacpp.base_url", base_url);
    config_set_override("provider", "test");
    config_set_override("model", "model");

    select_provider(state, "llamacpp");

    EXPECT(g_apply_calls == 1);
    EXPECT_STR_EQ(config_str("model"), "served.gguf");
    EXPECT(g_applied_provider != NULL && g_applied_provider != &live);
    if (g_applied_provider && g_applied_provider != &live) {
        EXPECT(g_applied_provider->model_discovered);
        g_applied_provider->destroy(g_applied_provider);
    }
    loopback_stop(&server);
    free(base_url);

    /* The next launch rediscovers rather than pinning what this server served. */
    config_free();
    config_init();
    EXPECT_STR_EQ(config_str("provider"), "llamacpp");
    EXPECT(config_str("model") == NULL);

    config_free();
    unsetenv("XDG_STATE_HOME");
}

/* Resuming a session recorded under a former provider id with an otherwise unchanged
 * selection takes the fast path: no reconstruction, no diagnostics, no run override. */
static void test_restore_session_former_id_fast_path(void)
{
    reset();
    struct agent_state *state = fresh_state();
    struct provider live = {.name = "llama.cpp", .id = "llamacpp"};
    struct agent_session session = {0};
    session.model = xstrdup("m1");
    state->provider = &live;
    state->session = &session;

    unsigned long diagnostics_before = hax_diag_sequence();
    select_restore_session(state, "llama.cpp", "m1", NULL, NULL);
    EXPECT(g_apply_calls == 0);
    EXPECT(hax_diag_sequence() == diagnostics_before);
    EXPECT_STR_EQ(config_source("provider"), "default");
    free(session.model);
}

static void test_restore_session_reconstructs_or_keeps_live(void)
{
    reset();
    setenv("DEEPSEEK_API_KEY", "test-key", 1);
    struct agent_state *state = fresh_state();
    struct provider live = {.name = "test", .id = "test"};
    struct agent_session session = {.model = "m"};
    state->provider = &live;
    state->session = &session;
    config_set_override("provider", "test");

    /* Recorded history never moves silently to another backend. */
    select_restore_session(state, "nonesuch", "m", NULL, NULL);
    select_restore_session(state, "deepseek", NULL, NULL, NULL); /* no model resolves */
    EXPECT(g_apply_calls == 0);
    EXPECT_STR_EQ(config_str("provider"), "test");

    select_restore_session(state, "mock", "mock-model", NULL, NULL);
    EXPECT(g_apply_calls == 1);
    EXPECT(g_apply_announce == APPLY_BANNER_WHEN_EMPTY);
    EXPECT_STR_EQ(config_str("provider"), "mock");
    if (g_applied_provider && g_applied_provider != &live)
        g_applied_provider->destroy(g_applied_provider);

    unsetenv("DEEPSEEK_API_KEY");
    config_free();
}

static void test_preset_applies_whole_selection(void)
{
    reset();
    setenv("XDG_STATE_HOME", t_tempdir(), 1);
    setenv("DEEPSEEK_API_KEY", "test-key", 1);
    EXPECT(config_load("{\"presets\": {\"sol\": {\"provider\": \"mock\"},"
                       "\"bare\": {\"provider\": \"deepseek\"}}}") == 0);
    struct agent_state *state = fresh_state();
    struct provider live = {.name = "test", .id = "test"};
    struct agent_session session = {.model = "m"};
    state->provider = &live;
    state->session = &session;
    config_set_override("provider", "test");

    /* A preset promises a whole selection, so one without a model is refused. */
    EXPECT(select_preset(state, "bare", 1) == -1);
    EXPECT(g_apply_calls == 0);
    EXPECT_STR_EQ(config_str("provider"), "test");

    EXPECT(select_preset(state, "sol", 1) == 0);
    EXPECT(g_apply_calls == 1);
    EXPECT(g_apply_announce == APPLY_BANNER_WHEN_EMPTY);
    EXPECT_STR_EQ(config_str("preset"), "sol");
    if (g_applied_provider && g_applied_provider != &live)
        g_applied_provider->destroy(g_applied_provider);

    /* `/new <preset>` prints its own banner after resetting. */
    EXPECT(select_preset(state, "sol", 0) == 0);
    EXPECT(g_apply_announce == APPLY_SILENT);
    if (g_applied_provider && g_applied_provider != &live)
        g_applied_provider->destroy(g_applied_provider);

    unsetenv("DEEPSEEK_API_KEY");
    config_free();
    unsetenv("XDG_STATE_HOME");
}

int main(void)
{
    picker_set_runner(scripted_picker);
    test_unknown_setting();
    test_readonly_paths();
    test_set_and_default();
    test_setting_change_rearms_compaction();
    test_invalid_value();
    test_canonicalization();
    test_tristate_alias_normalizes();
    test_show_current();
    test_picker_preseeds_mixed_value();
    test_picker_commits_choice();
    test_effort_persists_after_reconfiguration();
    test_effort_argument_applies_without_picker();
    test_effort_default_clears_without_levels();
    test_effort_choices_follow_live_model();
    test_model_choices_come_from_listing();
    test_provider_choices_list_sorted_ids();
    test_provider_picker_skips_unoffered();
    test_config_key_choices_follow_picker();
    test_config_value_choices_follow_setting();
    test_tint_choices_list_tints();
    test_effort_argument_waits_for_model_probe();
    test_model_argument_carries_requested_effort();
    test_provider_argument_switches_without_picker();
    test_provider_argument_keeps_discovered_model();
    test_restore_session_former_id_fast_path();
    test_restore_session_reconstructs_or_keeps_live();
    test_preset_applies_whole_selection();
    T_REPORT();
}
