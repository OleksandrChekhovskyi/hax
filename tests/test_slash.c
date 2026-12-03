/* SPDX-License-Identifier: MIT */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agent.h"
#include "agent_core.h"
#include "compact.h"
#include "config.h"
#include "harness.h"
#include "item.h"
#include "model_meta.h"
#include "output.h"
#include "session_picker.h"
#include "slash.h"
#include "xalloc.h"
#include "render/render_ctx.h"
#include "terminal/input_core.h"

/* ---------- REPL doubles ---------- */

enum request {
    REQUEST_NEW,
    REQUEST_RESUME,
    REQUEST_COMPACT,
    REQUEST_UNDO,
    REQUEST_FORK,
    REQUEST_APPLY,
};

#define MAX_REQUESTS 4

/* What slash commands asked the REPL to do, in order. */
static struct {
    enum request kinds[MAX_REQUESTS];
    size_t count;
    size_t turn_index;            /* latest undo or fork */
    char *argument;               /* latest resume path or compact instructions */
    enum apply_announce announce; /* latest apply */
    struct provider *applied;     /* owned: a provider apply took over */
} requests;

static void record_request(enum request kind, const char *argument)
{
    if (requests.count < MAX_REQUESTS)
        requests.kinds[requests.count] = kind;
    requests.count++;
    free(requests.argument);
    requests.argument = argument ? xstrdup(argument) : NULL;
}

static void forget_requests(void)
{
    free(requests.argument);
    if (requests.applied)
        requests.applied->destroy(requests.applied);
    memset(&requests, 0, sizeof(requests));
}

static int requested_only(enum request kind)
{
    return requests.count == 1 && requests.kinds[0] == kind;
}

static void record_new_conversation(struct agent_state *state)
{
    (void)state;
    record_request(REQUEST_NEW, NULL);
}

static void record_resume(struct agent_state *state, const char *path)
{
    (void)state;
    record_request(REQUEST_RESUME, path);
}

static int record_compact(struct agent_state *state, const char *instructions,
                          enum compact_reason reason)
{
    (void)state;
    EXPECT(reason == COMPACT_MANUAL);
    record_request(REQUEST_COMPACT, instructions);
    return 0;
}

static void record_undo(struct agent_state *state, size_t turn_index)
{
    (void)state;
    record_request(REQUEST_UNDO, NULL);
    requests.turn_index = turn_index;
}

static void record_fork(struct agent_state *state, size_t turn_index)
{
    (void)state;
    record_request(REQUEST_FORK, NULL);
    requests.turn_index = turn_index;
}

/* A provider distinct from the live one transfers ownership, as in agent_apply_settings. */
static void record_apply(struct agent_state *state, struct provider *provider,
                         enum apply_announce announce)
{
    record_request(REQUEST_APPLY, NULL);
    requests.announce = announce;
    if (provider != state->provider) {
        if (requests.applied)
            requests.applied->destroy(requests.applied);
        requests.applied = provider;
    }
}

static void ignore_display_refresh(struct agent_state *state)
{
    (void)state;
}

static const struct agent_ops OPS = {
    .new_conversation = record_new_conversation,
    .resume_session = record_resume,
    .compact = record_compact,
    .undo = record_undo,
    .fork_conversation = record_fork,
    .apply_settings = record_apply,
    .display_refresh = ignore_display_refresh,
};

/* Scripted /resume picker: whether it opened, and the path it returns. */
static int scripted_picker_opened = 0;
static const char *scripted_session_path = NULL;

static char *scripted_session_picker(const char *cwd, const char *exclude_path, int *picker_opened)
{
    (void)cwd;
    (void)exclude_path;
    if (picker_opened)
        *picker_opened = scripted_picker_opened;
    return scripted_session_path ? xstrdup(scripted_session_path) : NULL;
}

/* ---------- selection fixture: real select.c against a fake live provider ---------- */

static size_t list_test_efforts(struct provider *provider, const char *const **efforts)
{
    (void)provider;
    static const char *const levels[] = {"low", "high"};
    *efforts = levels;
    return sizeof(levels) / sizeof(levels[0]);
}

struct selection {
    struct render_ctx render;
    struct agent_session session;
    struct provider live;
    struct agent_state state;
};

static void selection_init(struct selection *f, const char *config_json)
{
    config_free();
    setenv("XDG_STATE_HOME", t_tempdir(), 1);
    EXPECT(config_load(config_json) == 0);
    config_set_override("provider", "test");
    config_set_override("model", "model");

    memset(f, 0, sizeof(*f));
    f->render.disp.committed_newlines = 1;
    f->session.model = xstrdup("model");
    f->live = (struct provider){.name = "test", .id = "test", .list_efforts = list_test_efforts};
    f->state = (struct agent_state){
        .ops = &OPS, .session = &f->session, .provider = &f->live, .render = &f->render};
    forget_requests();
}

static void selection_free(struct selection *f)
{
    forget_requests();
    model_meta_release(&f->live);
    agent_session_free(&f->session);
    free(f->state.pending_preseed);
    config_free();
    unsetenv("XDG_STATE_HOME");
}

/* ---------- dispatcher: not-a-command / unknown / bad usage ---------- */

struct dispatch_call {
    const char *line;
    struct agent_state *state;
    enum slash_result result;
};

static void do_dispatch(void *user)
{
    struct dispatch_call *c = user;
    c->result = slash_dispatch(c->line, c->state);
}

static void test_dispatch_not_a_command(void)
{
    struct agent_state state = {.ops = &OPS};
    struct dispatch_call c = {.line = "hello world", .state = &state};
    char *out = t_capture_stdout(do_dispatch, &c);
    EXPECT(c.result == SLASH_NOT_A_COMMAND);
    EXPECT_STR_EQ(out, "");
    free(out);

    c.line = "";
    out = t_capture_stdout(do_dispatch, &c);
    EXPECT(c.result == SLASH_NOT_A_COMMAND);
    EXPECT_STR_EQ(out, "");
    free(out);
}

static void test_dispatch_unknown(void)
{
    struct render_ctx r = {0};
    r.disp.committed_newlines = 1; /* models the cursor one line below the echoed command */
    struct agent_state state = {.ops = &OPS, .render = &r};
    struct dispatch_call c = {.line = "/nonesuch", .state = &state};
    char *out = t_capture_stdout(do_dispatch, &c);
    EXPECT(c.result == SLASH_UNKNOWN);
    EXPECT(strstr(out, "/nonesuch") != NULL);
    EXPECT(strstr(out, "/help") != NULL);
    free(out);
}

static void test_dispatch_path_falls_through(void)
{
    /* Command parsing must not consume absolute paths intended for the model. */
    struct agent_state state = {.ops = &OPS};
    const char *paths[] = {
        "/tmp/repro.c crashes, inspect it",
        "/etc/passwd is owned by root",
        "/usr/local/bin/foo",
        "/help.txt is a file",
    };
    for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        struct dispatch_call c = {.line = paths[i], .state = &state};
        char *out = t_capture_stdout(do_dispatch, &c);
        EXPECT(c.result == SLASH_NOT_A_COMMAND);
        EXPECT_STR_EQ(out, "");
        free(out);
    }
}

static void test_dispatch_control_bytes_fall_through(void)
{
    /* Echoing an invalid command token could execute its terminal control bytes. */
    struct agent_state state = {.ops = &OPS};
    struct dispatch_call c = {.line = "/\x1b[2J", .state = &state};
    char *out = t_capture_stdout(do_dispatch, &c);
    EXPECT(c.result == SLASH_NOT_A_COMMAND);
    EXPECT_STR_EQ(out, "");
    free(out);
}

static void test_dispatch_bare_slash_falls_through(void)
{
    struct agent_state state = {.ops = &OPS};
    struct dispatch_call c = {.line = "/", .state = &state};
    char *out = t_capture_stdout(do_dispatch, &c);
    EXPECT(c.result == SLASH_NOT_A_COMMAND);
    EXPECT_STR_EQ(out, "");
    free(out);

    c.line = "/   ";
    out = t_capture_stdout(do_dispatch, &c);
    EXPECT(c.result == SLASH_NOT_A_COMMAND);
    EXPECT_STR_EQ(out, "");
    free(out);
}

static void test_dispatch_bad_usage(void)
{
    struct render_ctx r = {0};
    r.disp.committed_newlines = 1;
    struct agent_state state = {.ops = &OPS, .render = &r};
    struct dispatch_call c = {.line = "/help foo", .state = &state};
    char *out = t_capture_stdout(do_dispatch, &c);
    EXPECT(c.result == SLASH_BAD_USAGE);
    EXPECT(strstr(out, "/help") != NULL);
    free(out);
}

/* ---------- /help ---------- */

static void test_help_lists_commands_and_shortcuts(void)
{
    struct render_ctx r = {0};
    r.disp.committed_newlines = 1;
    struct agent_state state = {.ops = &OPS, .render = &r};
    struct dispatch_call c = {.line = "/help", .state = &state};
    char *out = t_capture_stdout(do_dispatch, &c);
    EXPECT(c.result == SLASH_HANDLED);

    EXPECT(strstr(out, "commands") != NULL);
    EXPECT(strstr(out, "/new") != NULL);
    EXPECT(strstr(out, "start a fresh conversation [preset]") != NULL);
    EXPECT(strstr(out, "/clear") != NULL);
    EXPECT(strstr(out, "/help") != NULL);
    EXPECT(strstr(out, "shortcuts") != NULL);
    EXPECT(strstr(out, "esc") != NULL);
    EXPECT(strstr(out, "ctrl-t") != NULL);
    free(out);
}

static void test_help_wraps_to_narrow_width(void)
{
    struct render_ctx r = {0};
    r.disp.committed_newlines = 1;
    struct agent_state state = {.ops = &OPS, .render = &r};
    struct dispatch_call c = {.line = "/help", .state = &state};

    setenv("HAX_DISPLAY_WIDTH", "30", 1);
    char *raw = t_capture_stdout(do_dispatch, &c);
    unsetenv("HAX_DISPLAY_WIDTH");
    EXPECT(c.result == SLASH_HANDLED);

    char *out = t_strip_sgr(raw);
    free(raw);
    t_expect_rows_fit(out, 30);
    /* The longest summaries survive the stacked narrow layout intact. */
    EXPECT(strstr(out, "shift-enter") != NULL);
    EXPECT(strstr(out, "configured to send") != NULL);
    free(out);
}

/* ---------- /new and its alias /clear ---------- */

static void seed_session(struct agent_session *session)
{
    agent_session_add_user(session, "first prompt");
    agent_session_append(
        session, (struct item){.kind = ITEM_ASSISTANT_MESSAGE, .text = xstrdup("first reply")});
    agent_session_add_user(session, "second prompt");
}

static char *dispatch(const char *line, struct agent_state *state, enum slash_result *result)
{
    struct dispatch_call c = {.line = line, .state = state};
    char *out = t_capture_stdout(do_dispatch, &c);
    if (result)
        *result = c.result;
    return out;
}

static void expect_handled(const char *line, struct agent_state *state)
{
    enum slash_result result;
    free(dispatch(line, state, &result));
    EXPECT(result == SLASH_HANDLED);
}

static const char PRESETS[] = "{\"presets\": {\"work\": {\"provider\": \"mock\"},"
                              "\"focus\": {\"provider\": \"mock\"}}}";

static void test_new_requests_fresh_conversation(void)
{
    struct selection f;
    selection_init(&f, NULL);

    expect_handled("/new", &f.state);
    EXPECT(requested_only(REQUEST_NEW));

    forget_requests();
    expect_handled("/clear", &f.state);
    EXPECT(requested_only(REQUEST_NEW));
    selection_free(&f);
}

static void test_new_with_preset_applies_then_resets(void)
{
    const char *const lines[] = {"/new work", "/clear work"};
    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); i++) {
        struct selection f;
        selection_init(&f, PRESETS);

        expect_handled(lines[i], &f.state);
        EXPECT(requests.count == 2);
        EXPECT(requests.kinds[0] == REQUEST_APPLY && requests.kinds[1] == REQUEST_NEW);
        /* The reset prints its own banner. */
        EXPECT(requests.announce == APPLY_SILENT);
        EXPECT_STR_EQ(config_str("preset"), "work");
        selection_free(&f);
    }
}

static void test_new_keeps_conversation_when_preset_fails(void)
{
    struct selection f;
    selection_init(&f, PRESETS);

    expect_handled("/new nwo", &f.state);
    EXPECT(requests.count == 0);
    selection_free(&f);
}

static void test_preset_save_takes_name_and_tint(void)
{
    struct selection f;
    selection_init(&f, NULL);
    /* Saving enters the preset, which constructs its provider. */
    config_set_override("provider", "mock");

    expect_handled("/preset-save scout rose", &f.state);
    EXPECT(config_preset_exists("scout"));
    EXPECT_STR_EQ(config_str("preset"), "scout");
    EXPECT_STR_EQ(config_preset_tint("scout"), "rose");

    forget_requests();
    expect_handled("/preset-save", &f.state);
    EXPECT(requests.count == 0);
    EXPECT_STR_EQ(f.state.pending_preseed, "/preset-save ");
    selection_free(&f);
}

static void test_selection_commands_reach_their_selectors(void)
{
    struct selection f;

    selection_init(&f, NULL);
    expect_handled("/provider mock", &f.state);
    EXPECT(requested_only(REQUEST_APPLY));
    EXPECT_STR_EQ(config_str("provider"), "mock");
    selection_free(&f);

    selection_init(&f, NULL);
    expect_handled("/model vendor/model-1", &f.state);
    EXPECT(requested_only(REQUEST_APPLY));
    EXPECT_STR_EQ(config_str("model"), "vendor/model-1");
    selection_free(&f);

    selection_init(&f, NULL);
    expect_handled("/effort high", &f.state);
    EXPECT(requested_only(REQUEST_APPLY));
    EXPECT_STR_EQ(config_str("effort"), "high");

    /* Without an argument the picker decides, and it cannot open without a tty. */
    forget_requests();
    expect_handled("/effort", &f.state);
    EXPECT(requests.count == 0);
    EXPECT_STR_EQ(config_str("effort"), "high");
    selection_free(&f);
}

static void test_dispatch_trims_trailing_whitespace(void)
{
    struct selection f;
    selection_init(&f, PRESETS);

    expect_handled("/help   ", &f.state);

    /* Completion leaves a space after the argument it fills in. */
    expect_handled("/preset  focus \t", &f.state);
    EXPECT(requested_only(REQUEST_APPLY));
    EXPECT_STR_EQ(config_str("preset"), "focus");
    selection_free(&f);
}

static void test_compact_passes_instructions(void)
{
    struct render_ctx r = {0};
    r.disp.committed_newlines = 1;
    struct agent_state state = {.ops = &OPS, .render = &r};

    expect_handled("/compact keep the API notes", &state);
    EXPECT(requested_only(REQUEST_COMPACT));
    EXPECT_STR_EQ(requests.argument, "keep the API notes");
    forget_requests();
}

static void test_resume_cancelled_picker_keeps_newline_state(void)
{
    /* Cancellation erases an opened picker back to the separator row. */
    scripted_picker_opened = 1;
    scripted_session_path = NULL;
    struct render_ctx r = {0};
    r.disp.committed_newlines = 1;
    struct agent_state state = {.ops = &OPS, .render = &r};

    expect_handled("/resume", &state);
    EXPECT(r.disp.committed_newlines == 2);
    EXPECT(requests.count == 0);
}

static void test_resume_selected_session_keeps_newline_state(void)
{
    /* Selection also erases the picker before replay begins. */
    scripted_picker_opened = 1;
    scripted_session_path = "/tmp/some-session.jsonl";
    struct render_ctx r = {0};
    r.disp.committed_newlines = 1;
    struct agent_state state = {.ops = &OPS, .render = &r};

    expect_handled("/resume", &state);
    EXPECT(r.disp.committed_newlines == 2);
    EXPECT(requested_only(REQUEST_RESUME));
    EXPECT_STR_EQ(requests.argument, "/tmp/some-session.jsonl");
    forget_requests();
}

static void test_resume_no_picker_repairs_newline_state(void)
{
    /* Without a picker, its raw note leaves the cursor below the separator row. */
    scripted_picker_opened = 0;
    scripted_session_path = NULL;
    struct render_ctx r = {0};
    r.disp.committed_newlines = 1;
    struct agent_state state = {.ops = &OPS, .render = &r};

    expect_handled("/resume", &state);
    EXPECT(r.disp.committed_newlines == 1);
    EXPECT(requests.count == 0);
}

/* ---------- /undo and /fork routing ---------- */

static void test_undo_fork_empty_conversation(void)
{
    struct render_ctx r = {0};
    r.disp.committed_newlines = 1;
    struct agent_session s = {0};
    struct agent_state state = {.ops = &OPS, .session = &s, .render = &r};

    char *out = dispatch("/undo", &state, NULL);
    EXPECT(strstr(out, "nothing to undo") != NULL);
    free(out);

    out = dispatch("/fork", &state, NULL);
    EXPECT(strstr(out, "nothing to fork") != NULL);
    free(out);
    EXPECT(requests.count == 0);
}

static void test_undo_fork_count_turns_back(void)
{
    struct agent_session s = {0};
    seed_session(&s);
    struct render_ctx r = {0};
    r.disp.committed_newlines = 1;
    struct agent_state state = {.ops = &OPS, .session = &s, .render = &r};

    expect_handled("/undo 1", &state);
    EXPECT(requested_only(REQUEST_UNDO));
    EXPECT(requests.turn_index == 1);

    forget_requests();
    expect_handled("/fork 2", &state);
    EXPECT(requested_only(REQUEST_FORK));
    EXPECT(requests.turn_index == 0);

    /* 0 forks at the tip, past every turn. */
    forget_requests();
    expect_handled("/fork 0", &state);
    EXPECT(requested_only(REQUEST_FORK));
    EXPECT(requests.turn_index == 2);

    forget_requests();
    char *out = dispatch("/undo 3", &state, NULL);
    EXPECT(strstr(out, "takes a number") != NULL);
    free(out);
    EXPECT(requests.count == 0);
    agent_session_free(&s);
}

static void test_compaction_seed_history_rules(void)
{
    /* A synthetic compaction seed is history but not a selectable user turn. */
    struct agent_session s = {0};
    agent_session_append(&s, (struct item){.kind = ITEM_USER_MESSAGE,
                                           .text = xstrdup("seed"),
                                           .origin = ITEM_ORIGIN_COMPACT_SEED});
    struct render_ctx r = {0};
    r.disp.committed_newlines = 1;
    struct agent_state state = {.ops = &OPS, .session = &s, .render = &r};

    char *out = dispatch("/fork 0", &state, NULL);
    EXPECT(strstr(out, "nothing to fork") == NULL);
    free(out);
    EXPECT(requested_only(REQUEST_FORK));
    EXPECT(requests.turn_index == 0);

    forget_requests();
    out = dispatch("/fork 0\t", &state, NULL);
    EXPECT(strstr(out, "takes a number") == NULL);
    free(out);
    EXPECT(requested_only(REQUEST_FORK));

    forget_requests();
    out = dispatch("/undo 1", &state, NULL);
    EXPECT(strstr(out, "nothing to undo") != NULL);
    free(out);

    out = dispatch("/fork", &state, NULL);
    EXPECT(strstr(out, "nothing to fork") != NULL);
    free(out);
    EXPECT(requests.count == 0);

    agent_session_free(&s);
}

/* ---------- /session and /tasks routing ---------- */

/* Their modules test the output; this pins the table entries that reach them. */
static void test_status_commands_reach_their_modules(void)
{
    struct render_ctx r = {0};
    r.disp.committed_newlines = 1;
    struct agent_state state = {.ops = &OPS, .render = &r};

    struct dispatch_call c = {.line = "/session", .state = &state};
    char *out = t_capture_stdout(do_dispatch, &c);
    EXPECT(c.result == SLASH_HANDLED);
    EXPECT(strstr(out, "provider") != NULL);
    free(out);

    c = (struct dispatch_call){.line = "/tasks", .state = &state};
    out = t_capture_stdout(do_dispatch, &c);
    EXPECT(c.result == SLASH_HANDLED);
    EXPECT(strstr(out, "no background tasks") != NULL);
    free(out);
}

/* ---------- completion and prompt hints ---------- */

static struct agent_state completion_state;
static struct input_completer slash_completer;

static void expect_completion(const char *text, const char *expected)
{
    char *completion = slash_completer.complete(text, slash_completer.user);

    if (!expected)
        EXPECT(completion == NULL);
    else if (!completion)
        FAIL("no completion for '%s', expected '%s'", text, expected);
    else
        EXPECT_STR_EQ(completion, expected);
    free(completion);
}

static void expect_candidates(const char *text, const char *expected)
{
    char *candidates = slash_completer.candidates(text, slash_completer.user);

    if (!expected)
        EXPECT(candidates == NULL);
    else if (!candidates)
        FAIL("no candidates for '%s', expected '%s'", text, expected);
    else
        EXPECT_STR_EQ(candidates, expected);
    free(candidates);
}

static void test_complete_names_and_aliases(void)
{
    expect_completion("mo", "model ");
    expect_completion("cle", "clear ");
    expect_completion("pre", "preset");
    expect_completion("zzz", NULL);
}

static void test_name_candidates_list_ambiguous_prefixes(void)
{
    expect_candidates("c", "  /clear /config /compact /copy");
    expect_candidates("mo", NULL);
    expect_candidates("", "  see /help");
}

static void test_complete_preset_arguments(void)
{
    EXPECT(config_load("{\"presets\": {\"review\": {\"provider\": \"mock\"},"
                       "\"fast\": {\"provider\": \"mock\"},"
                       "\"focus\": {\"provider\": \"mock\"},"
                       "\"code review\": {\"provider\": \"mock\"},"
                       "\"code write\": {\"provider\": \"mock\"}}}") == 0);

    expect_completion("preset r", "preset review ");
    expect_completion("preset  re", "preset  review ");
    expect_completion("new re", "new review ");
    expect_completion("clear re", "clear review ");
    expect_candidates("preset ", "  fast focus review");

    expect_completion("preset c", NULL);
    expect_completion("preset review r", NULL);
    expect_completion("compact r", NULL);
    expect_completion("zzz r", NULL);

    EXPECT(config_load(NULL) == 0);
    expect_completion("preset ", NULL);
    expect_candidates("preset ", NULL);
}

/* Selectors' own tests cover their lists; these pin what slash makes of the live state. */
static void test_complete_selection_arguments(void)
{
    static const char *const models[] = {"anthropic/claude-sonnet-4", "openai/gpt-5",
                                         "openai/gpt-5-mini", NULL};
    struct agent_session session = {.model = "openai/gpt-5"};
    struct provider provider = {
        .name = "test", .list_efforts = list_test_efforts, .keep_model_order = 1};
    model_meta_store_ids(&provider, models);
    completion_state.session = &session;
    completion_state.provider = &provider;

    expect_completion("provider deeps", "provider deepseek ");
    expect_completion("effort h", "effort high ");
    expect_candidates("effort ", "  low high default");
    expect_completion("effort high h", NULL);
    expect_completion("model op", "model openai/");
    expect_completion("model openai/", "model openai/gpt-5");
    expect_completion("model gpt", NULL);
    expect_candidates("model ", "  anthropic/ openai/");
    expect_candidates("model openai/gpt", "  gpt-5 gpt-5-mini");

    completion_state.session = NULL;
    completion_state.provider = NULL;
    model_meta_release(&provider);
}

static void test_complete_config_arguments(void)
{
    expect_completion("config ba", "config bash.");
    expect_completion("config theme da", "config theme dark ");
    expect_completion("config theme dark da", NULL);
}

static void test_complete_preset_save_arguments(void)
{
    EXPECT(config_load("{\"presets\": {\"review\": {\"provider\": \"mock\"}}}") == 0);

    expect_completion("preset-save r", "preset-save review ");
    expect_completion("preset-save review t", "preset-save review teal ");
    expect_completion("preset-save review teal t", NULL);

    EXPECT(config_load(NULL) == 0);
}

static void test_complete_task_arguments(void)
{
    expect_completion("tasks k", "tasks kill ");
    expect_completion("tasks kill a", "tasks kill all ");
}

static void test_complete_login_arguments(void)
{
    setenv("XDG_STATE_HOME", t_tempdir(), 1);
    expect_completion("login c", "login codex ");
    expect_completion("login codex c", NULL);
    /* Nothing is logged in to log out of. */
    expect_completion("logout c", NULL);
}

static int match_word(const char *buffer, size_t cursor, size_t *start, size_t *end)
{
    return slash_completer.match(buffer, strlen(buffer), cursor, start, end, slash_completer.user);
}

static void test_completer_matches_word_at_cursor(void)
{
    size_t start = 999;
    size_t end = 999;

    EXPECT(match_word("/mo", 3, &start, &end) == 1);
    EXPECT(start == 1);
    EXPECT(end == 3);

    EXPECT(match_word("/", 1, &start, &end) == 1);
    EXPECT(start == 1);
    EXPECT(end == 1);

    EXPECT(match_word("/mo x", 3, &start, &end) == 1);
    EXPECT(end == 3);

    /* The span runs from the name through the argument word ending at the cursor. */
    EXPECT(match_word("/preset x", 9, &start, &end) == 1);
    EXPECT(start == 1);
    EXPECT(end == 9);
    EXPECT(match_word("/preset ", 8, &start, &end) == 1);
    EXPECT(end == 8);

    EXPECT(match_word("/preset x", 8, &start, &end) == 0);
    EXPECT(match_word("/compact @src", 13, &start, &end) == 0);
    EXPECT(match_word("/zzz x", 6, &start, &end) == 0);
    EXPECT(match_word("/mo", 2, &start, &end) == 0);
    EXPECT(match_word("/new\nfoo", 8, &start, &end) == 0);
    EXPECT(match_word("/home/x", 7, &start, &end) == 0);
    EXPECT(match_word("hello", 5, &start, &end) == 0);
    EXPECT(match_word("@foo", 4, &start, &end) == 0);
    EXPECT(match_word("", 0, &start, &end) == 0);
}

static void expect_hint(const char *line, const char *expected)
{
    char *hint = slash_hint(line);

    if (!expected)
        EXPECT(hint == NULL);
    else if (!hint)
        FAIL("no hint for '%s', expected '%s'", line, expected);
    else
        EXPECT_STR_EQ(hint, expected);
    free(hint);
}

static void test_hint_shows_argument_placeholder(void)
{
    expect_hint("/new", " [preset]");
    expect_hint("/new ", "[preset]");
    expect_hint("/new   ", "[preset]");
    expect_hint("/preset", " [name]");
    expect_hint("/clear", " [preset]");
    expect_hint("/effort", " [level]");
}

static void test_hint_shows_later_argument_placeholder(void)
{
    expect_hint("/preset-save review ", "[tint]");
    expect_hint("/preset-save review", NULL);
    expect_hint("/preset-save review teal ", NULL);
    expect_hint("/config theme ", "[value]");
    expect_hint("/config  theme  ", "[value]");
    expect_hint("/config catalog.url ", NULL);
    expect_hint("/config zzz ", NULL);
    expect_hint("/tasks kill ", "<id>... | all");
    expect_hint("/tasks kill t1 ", NULL);
}

static void test_hint_stays_quiet_otherwise(void)
{
    expect_hint("/mo", NULL);
    expect_hint("/pre", NULL);
    expect_hint("/", NULL);
    expect_hint("/zzz", NULL);
    expect_hint("/zzz x", NULL);
    expect_hint("/copy", NULL);
    expect_hint("/copy ", NULL);
    expect_hint("/model foo", NULL);
    expect_hint("/new foo", NULL);
}

static void test_hint_ignores_non_commands(void)
{
    expect_hint("", NULL);
    expect_hint("hello", NULL);
    expect_hint("/home/x", NULL);
    expect_hint("/mo\n", NULL);
    expect_hint("/new\nfoo", NULL);
}

int main(void)
{
    session_picker_set_runner(scripted_session_picker);
    slash_completer_init(&slash_completer, &completion_state);

    test_dispatch_not_a_command();
    test_dispatch_unknown();
    test_dispatch_path_falls_through();
    test_dispatch_control_bytes_fall_through();
    test_dispatch_bare_slash_falls_through();
    test_dispatch_bad_usage();
    test_help_lists_commands_and_shortcuts();
    test_help_wraps_to_narrow_width();
    test_new_requests_fresh_conversation();
    test_new_with_preset_applies_then_resets();
    test_new_keeps_conversation_when_preset_fails();
    test_preset_save_takes_name_and_tint();
    test_selection_commands_reach_their_selectors();
    test_dispatch_trims_trailing_whitespace();
    test_compact_passes_instructions();
    test_resume_cancelled_picker_keeps_newline_state();
    test_resume_selected_session_keeps_newline_state();
    test_resume_no_picker_repairs_newline_state();
    test_undo_fork_empty_conversation();
    test_undo_fork_count_turns_back();
    test_compaction_seed_history_rules();
    test_status_commands_reach_their_modules();
    test_complete_names_and_aliases();
    test_name_candidates_list_ambiguous_prefixes();
    test_complete_preset_arguments();
    test_complete_selection_arguments();
    test_complete_config_arguments();
    test_complete_preset_save_arguments();
    test_complete_task_arguments();
    test_complete_login_arguments();
    test_completer_matches_word_at_cursor();
    test_hint_shows_argument_placeholder();
    test_hint_shows_later_argument_placeholder();
    test_hint_stays_quiet_otherwise();
    test_hint_ignores_non_commands();
    T_REPORT();
}
