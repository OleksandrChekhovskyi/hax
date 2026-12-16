/* SPDX-License-Identifier: MIT */
#include "oneshot.h"

#include <errno.h>
#include <jansson.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "agent_core.h"
#include "agent_loop.h"
#include "agent_stats.h"
#include "agent_stream.h"
#include "buf.h"
#include "catalog.h"
#include "compact.h"
#include "config.h"
#include "diag.h"
#include "item.h"
#include "model_meta.h"
#include "provider.h"
#include "session.h"
#include "transcript.h"
#include "render/ctrl_strip.h"
#include "render/markdown.h"
#include "system/clock.h"
#include "terminal/ansi.h"
#include "terminal/interrupt.h"
#include "terminal/vt_resolve.h"
#include "tools/bash_process.h"

/* 128 + SIGINT, the shell convention for an interrupted command. */
#define ONESHOT_EXIT_INTERRUPTED 130

struct oneshot_state {
    struct provider *provider;
    struct agent_session session;
    struct transcript_log *transcript;
    struct session_log *session_log;
    /* Resumed history, live and undone, precedes this run's own records. */
    size_t run_from_item;
    size_t run_from_retired;
    long started_ms;
    long context_tokens;
    int json;           /* stream conversation records as JSONL on stdout */
    int json_opened;    /* the opening session record has been streamed */
    size_t json_cursor; /* session items already streamed */
    int json_errno;     /* first stream-write failure; 0 while the stream is healthy */
};

/* Signals latch synchronously, so polling and settling a stop request are the same read. */
static enum agent_signal oneshot_poll(void *user)
{
    (void)user;
    return agent_interrupt_signal();
}

/* Ends a startup wait on an abort. A pause lets the wait, the step in progress, finish, so the
 * prompt it records carries the settled effort. */
static int abort_requested(void *user)
{
    (void)user;
    return agent_interrupt_signal() == AGENT_SIGNAL_ABORT;
}

/* A failure is reported even under --json: the run goes on against the full window, and no
 * record says why. A cancellation is reported by the run's own stop diagnostic. */
static void report_compact_failure(const struct compact_result *result)
{
    if (result->outcome == COMPACT_PROVIDER_ERROR)
        hax_warn("compaction failed: %s",
                 result->error_message ? result->error_message : "stream failed");
    else if (result->outcome == COMPACT_NO_SUMMARY)
        hax_warn("compaction produced no summary");
    if (result->auto_suspended)
        hax_warn("automatic compaction off after %d failures", COMPACT_MAX_AUTO_FAILURES);
}

static int auto_compact(enum compact_reason reason, void *user)
{
    struct oneshot_state *state = user;
    struct compact_params params = {
        .session = &state->session,
        .provider = state->provider,
        .session_log = state->session_log,
        .transcript_log = state->transcript,
        .reason = reason,
        .hooks = {.user = state, .poll = oneshot_poll, .checkpoint = oneshot_poll},
    };
    struct compact_result result;

    compact_run(&params, &result);
    int completed = result.outcome == COMPACT_COMPLETE;
    if (!completed) {
        report_compact_failure(&result);
    } else if (!state->json) {
        int tty = isatty(fileno(stderr));
        fprintf(stderr, "%s[compacted context]%s\n", tty ? ANSI_DIM : "", tty ? ANSI_RESET : "");
    }
    compact_result_destroy(&result);
    return completed;
}

/* The --json stream on stdout; docs/sessions.md is the record contract. On a write failure
 * the run stops and exits nonzero rather than keep working unobserved. */

static void json_set_string(json_t *record, const char *key, const char *value)
{
    if (!value || !*value)
        return;
    json_t *string = json_string(value);
    if (string)
        json_object_set_new(record, key, string);
}

static void emit_json_record(struct oneshot_state *state, json_t *record)
{
    if (state->json_errno) {
        json_decref(record);
        return;
    }
    char *text = json_dumps(record, JSON_COMPACT);
    /* Consumers watch the stream live; a record must not sit in a pipe-sized buffer. */
    if (!text || fputs(text, stdout) == EOF || fputc('\n', stdout) == EOF || fflush(stdout) == EOF)
        state->json_errno = errno ? errno : EIO;
    free(text);
    json_decref(record);
}

/* The run's identity in the file-header schema: the session id once its file exists, and the
 * live selection, which on a resumed run reflects this run rather than the original header. The
 * consumer knows when it launched the process, so no timestamp is fabricated. */
static void emit_json_session_record(struct oneshot_state *state)
{
    const struct agent_session *session = &state->session;
    const char *preset = config_str("preset");
    char *cwd = getcwd(NULL, 0);
    struct session_header header = {
        .id = session_log_resume_hint(state->session_log),
        .cwd = cwd,
        .provider = agent_provider_id(state->provider),
        .model = session->model,
        .model_label = session->model_label,
        .effort = session->effort,
        .preset = (preset && *preset) ? preset : NULL,
    };
    emit_json_record(state, session_header_to_json(&header));
    free(cwd);
}

static void emit_json_opening(struct oneshot_state *state)
{
    if (!state->json_opened) {
        emit_json_session_record(state);
        state->json_opened = 1;
    }
}

static void emit_json_items(struct oneshot_state *state)
{
    emit_json_opening(state);
    while (!state->json_errno && state->json_cursor < state->session.n_items)
        emit_json_record(state, item_to_json(&state->session.items[state->json_cursor++]));
}

static void json_turn_begin(void *user)
{
    emit_json_items(user);
}

static void json_tool_seen(const struct item *call, void *user)
{
    (void)call;
    emit_json_items(user);
}

/* Seams sample the signal-latched requests and, in --json mode, stream freshly appended
 * records — tool results land mid-batch — without delaying them to the next turn. */
static enum agent_signal loop_checkpoint(void *user)
{
    struct oneshot_state *state = user;

    /* On abort, leave pending records to the post-loop drain: repair may still stamp them
     * (a killed tool's result), and the drain emits what the session file records. */
    if (!interrupt_abort_requested() && state->json) {
        emit_json_items(state);
        /* A dead stream means nobody is supervising the run: stop launching tools. */
        if (state->json_errno)
            return AGENT_SIGNAL_ABORT;
    }
    /* Sample after the emission too: a signal may land during a blocking write. */
    return agent_interrupt_signal();
}

static const char *loop_outcome_name(enum agent_loop_outcome outcome)
{
    switch (outcome) {
    case AGENT_LOOP_COMPLETE:
        return "complete";
    case AGENT_LOOP_PROVIDER_ERROR:
        return "error";
    case AGENT_LOOP_INTERRUPTED:
        return "interrupted";
    case AGENT_LOOP_PAUSED:
        return "paused";
    case AGENT_LOOP_MAX_TURNS:
        return "max_turns";
    }
    return "error";
}

/* The final turn's message text as plain -p prints it, minus the enforced trailing newline.
 * NULL when the turn produced no text. */
static char *collect_final_text(const struct item *items, size_t from, size_t to)
{
    struct buf text;
    buf_init(&text);
    for (size_t i = from; i < to; i++) {
        if (items[i].kind != ITEM_ASSISTANT_MESSAGE || !items[i].text || !*items[i].text)
            continue;
        if (text.len > 0 && text.data[text.len - 1] != '\n')
            buf_append(&text, "\n", 1);
        buf_append_str(&text, items[i].text);
    }
    if (text.len == 0) {
        buf_free(&text);
        return NULL;
    }
    return buf_steal(&text);
}

static void emit_json_result(struct oneshot_state *state, const struct agent_loop_result *result,
                             double spend, int spend_estimated)
{
    json_t *record = json_object();

    json_object_set_new(record, "type", json_string("result"));
    json_object_set_new(record, "outcome", json_string(loop_outcome_name(result->outcome)));
    if (result->outcome == AGENT_LOOP_COMPLETE) {
        char *text = collect_final_text(state->session.items, result->final_items_from,
                                        result->final_items_to);
        json_set_string(record, "text", text);
        free(text);
    }
    json_set_string(record, "error", result->error_message);
    json_object_set_new(record, "turns", json_integer(result->turns));
    json_object_set_new(record, "elapsed_ms", json_integer(monotonic_ms() - state->started_ms));
    if (state->context_tokens >= 0)
        json_object_set_new(record, "context_tokens", json_integer(state->context_tokens));
    if (spend > 0) {
        json_object_set_new(record, "cost", json_real(spend));
        if (spend_estimated)
            json_object_set_new(record, "cost_estimated", json_true());
    }
    json_set_string(record, "session_id", session_log_resume_hint(state->session_log));
    emit_json_record(state, record);
}

/* Resolve the session, fresh or resumed, with its logs. Returns -1 after printing a diagnostic. */
static int open_session(struct oneshot_state *state, const struct hax_opts *options)
{
    struct agent_session *session = &state->session;
    struct provider *provider = state->provider;

    struct session_loaded loaded = {0};
    if (options->resume_path) {
        if (session_load_all(options->resume_path, &loaded) != 0) {
            hax_err("could not resume session '%s'", options->resume_path);
            return -1;
        }
        agent_session_adopt(session, &loaded);
    }
    state->transcript =
        transcript_log_open(session->system_prompt, session->tools, session->n_tools);
    if (options->resume_path) {
        struct agent_resumed resumed;
        agent_session_prepare_resumed(session, provider, options->resume_path, &loaded.meta,
                                      state->transcript, &resumed);
        session_loaded_free(&loaded);
        state->session_log = resumed.session_log;
    } else if (agent_recording_enabled(provider)) {
        state->session_log =
            session_log_open(agent_provider_log_name(provider), session->model,
                             session->model_label, session->effort, config_str("preset"));
    }
    return 0;
}

static void print_start_banner(const struct oneshot_state *state, const struct hax_opts *options)
{
    const struct agent_session *session = &state->session;
    const char *provider_name = state->provider->name ? state->provider->name : "?";
    const char *model_label = session->model_label ? session->model_label : session->model;
    const char *preset = config_str("preset");
    int tty = isatty(fileno(stderr));

    /* Provenance remains useful in redirected diagnostics, so only the styling is TTY-gated. */
    if (preset && *preset)
        fprintf(stderr, "%shax [%s]: %s · %s", tty ? ANSI_DIM : "", preset, provider_name,
                model_label);
    else
        fprintf(stderr, "%shax: %s · %s", tty ? ANSI_DIM : "", provider_name, model_label);
    if (session->effort)
        fprintf(stderr, " · %s", session->effort);
    if (options->provider_autoselected)
        fprintf(stderr, " (auto-selected)");
    else if (options->resume_path)
        fprintf(stderr, " (resumed)");
    fprintf(stderr, "%s\n", tty ? ANSI_RESET : "");

    /* A fresh session's file appears only with the prompt, once the model's metadata settles;
     * a run stopped before then has nothing to resume. The id gets its own line, since it would
     * push the first one past common terminal widths and a reader can find it there by prefix. */
    const char *session_id = session_log_id(state->session_log);
    if (session_id)
        fprintf(stderr, "%ssession %s%s\n", tty ? ANSI_DIM : "", session_id, tty ? ANSI_RESET : "");
    fputc('\n', stderr);
}

/* The renderer rewraps words by moving the cursor back over what it wrote, which erases the wrong
 * cells wherever the terminal disagrees about a character's width, as it can over emoji. The whole
 * answer is known, so it is gathered here and settled into plain rows before printing. */
struct rendered_answer {
    struct buf bytes;
    int at_line_start; /* style escapes are zero-width, so only visible bytes decide this */
};

static void append_rendered(const char *bytes, size_t len, int is_raw, void *user)
{
    struct rendered_answer *answer = user;
    buf_append(&answer->bytes, bytes, len);
    if (!is_raw && len > 0)
        answer->at_line_start = bytes[len - 1] == '\n';
}

/* Formatting is for a person at a terminal that understands it; a pipe or file, as well as a dumb
 * terminal, keeps the model's text unformatted. */
static int markdown_enabled(void)
{
    if (!isatty(fileno(stdout)))
        return 0;
    const char *terminal_type = getenv("TERM");
    if (terminal_type && strcmp(terminal_type, "dumb") == 0)
        return 0;
    return config_bool("markdown");
}

static int print_assistant_messages(const struct item *items, size_t from, size_t to)
{
    struct rendered_answer answer = {.at_line_start = 1};
    buf_init(&answer.bytes);
    int width = md_cols();
    struct md_renderer *md = markdown_enabled() ? md_new(append_rendered, &answer, width) : NULL;

    for (size_t i = from; i < to; i++) {
        const char *text = items[i].text;
        if (items[i].kind != ITEM_ASSISTANT_MESSAGE || !text || !*text)
            continue;

        size_t text_len = strlen(text);
        if (md) {
            /* The wrapper counts escapes in the model's text as visible cells, so a wrap would
             * erase the wrong ones; they are untrusted terminal input anyway. */
            char *visible = ctrl_strip_dup(text);
            md_reset(md, width);
            md_feed(md, visible, strlen(visible));
            md_flush(md);
            free(visible);
            if (!answer.at_line_start) {
                buf_append(&answer.bytes, "\n", 1);
                answer.at_line_start = 1;
            }
        } else {
            fwrite(text, 1, text_len, stdout);
            if (text[text_len - 1] != '\n')
                fputc('\n', stdout);
        }
    }
    if (md) {
        vt_resolve(answer.bytes.data, answer.bytes.len, stdout);
        md_free(md);
    }
    buf_free(&answer.bytes);
    return fflush(stdout) == EOF || ferror(stdout) ? -1 : 0;
}

static int handle_loop_result(const struct oneshot_state *state,
                              const struct agent_loop_result *result, int max_turns)
{
    switch (result->outcome) {
    case AGENT_LOOP_COMPLETE:
        if (state->json)
            return 0;
        if (print_assistant_messages(state->session.items, result->final_items_from,
                                     result->final_items_to) < 0) {
            hax_err("cannot write the final answer: %s", strerror(errno));
            return 1;
        }
        return 0;
    case AGENT_LOOP_PROVIDER_ERROR:
        hax_err("provider error: %s",
                result->error_message ? result->error_message : "(no message)");
        return 1;
    case AGENT_LOOP_MAX_TURNS:
        hax_err("max turns (%d) exceeded; aborting", max_turns);
        return 1;
    case AGENT_LOOP_INTERRUPTED:
        /* A dead --json stream also aborts; its diagnostic is the write error reported later. */
        if (!interrupt_abort_requested())
            return 1;
        hax_err("interrupted");
        return ONESHOT_EXIT_INTERRUPTED;
    case AGENT_LOOP_PAUSED:
        hax_err("paused at a turn boundary");
        return 1;
    }
    return 1;
}

static void print_stats_line(const struct oneshot_state *state, double spend, int spend_approx,
                             int tty)
{
    char segments[AGENT_STATS_MAX_SEGMENTS][AGENT_STATS_SEGMENT_LEN];
    int segment_count = agent_format_stats_segments(
        segments, state->context_tokens, model_meta_context(state->provider, state->session.model),
        monotonic_ms() - state->started_ms, spend, spend_approx);

    fputs(tty ? ANSI_DIM : "", stderr);
    for (int i = 0; i < segment_count; i++)
        fprintf(stderr, "%s%s", i ? " · " : "", segments[i]);
    fprintf(stderr, "%s\n", tty ? ANSI_RESET : "");
}

static void print_exit_notes(struct oneshot_state *state, double spend, int spend_approx)
{
    const char *resume_hint = session_log_resume_hint(state->session_log);
    int have_stats = state->context_tokens >= 0 || spend > 0;
    if (!resume_hint && !have_stats)
        return;

    /* Preserve answer-before-diagnostics ordering when stdout and stderr share a destination. */
    fflush(stdout);
    int tty = isatty(fileno(stderr));
    fputc('\n', stderr);
    if (have_stats)
        print_stats_line(state, spend, spend_approx, tty);
    if (resume_hint)
        fprintf(stderr, "%sresume with: hax --resume=%s%s\n", tty ? ANSI_DIM : "", resume_hint,
                tty ? ANSI_RESET : "");
}

static void oneshot_state_destroy(struct oneshot_state *state)
{
    transcript_log_close(state->transcript);
    session_log_close(state->session_log);
    agent_session_free(&state->session);
}

/* Prepare the run up to its first provider call: process-wide signal dispositions, the resolved
 * session (fresh or resumed) with its logs, and the run announcement. Returns -1 after printing
 * a diagnostic; the caller owns state cleanup either way. */
static int start_run(struct oneshot_state *state, const char *prompt,
                     const struct hax_opts *options)
{
    struct provider *provider = state->provider;

    /* Headless mode still needs fatal signals to terminate its spawned process groups. The
     * graceful request handlers then cover the run from before its announcement to the end of
     * its provider work (end_graceful_window); startup waits poll their latch. */
    interrupt_install_fatal_signal_handlers();
    interrupt_set_fatal_signal_hook(bash_shell_pgids_kill);
    interrupt_clear_requests();
    interrupt_install_request_signal_handlers();
    /* A vanished stdout consumer must surface as a checked write error, not as SIGPIPE death,
     * which would skip killing spawned process groups and task cleanup. Tool children reset
     * to the default disposition before exec. */
    signal(SIGPIPE, SIG_IGN);

    /* The banner goes out before the metadata wait, so a supervisor sees the session id
     * immediately; settle_selection() corrects the effort it announced. */
    agent_session_init(&state->session, provider, options);
    if (!state->session.model || !*state->session.model) {
        hax_err("no model selected for provider '%s' — pass --model or set HAX_MODEL",
                provider->name ? provider->name : "?");
        return -1;
    }

    if (open_session(state, options) != 0)
        return -1;
    state->run_from_item = state->session.n_items;
    state->run_from_retired = state->session.n_retired;

    /* Resumed history is context, not this run's events: stream only what the run appends. */
    state->json_cursor = state->session.n_items;
    if (!prompt && agent_session_resume_tail(&state->session) == AGENT_RESUME_TAIL_EMPTY) {
        hax_err("the resumed session has no conversation to continue — pass a prompt");
        return -1;
    }

    /* --json's session and result records carry the banner's facts and the stats, so stderr
     * keeps only genuine diagnostics there. */
    if (!state->json)
        print_start_banner(state, options);
    return 0;
}

static void print_effort_change(const char *previous, const char *current)
{
    int tty = isatty(fileno(stderr));
    fprintf(stderr, "%shax: effort %s → %s%s\n", tty ? ANSI_DIM : "",
            previous ? previous : "(unset)", current ? current : "(unset)", tty ? ANSI_RESET : "");
}

/* Wait for the model metadata the first request depends on, then settle the effort the banner
 * announced from startup metadata, announcing a change. Returns -1 after printing a
 * diagnostic. */
static int settle_selection(struct oneshot_state *state)
{
    struct provider *provider = state->provider;

    /* Unbounded on the probe, unlike the REPL's wait: no prompt needs to stay responsive, and a
     * router probe may be loading the very model the run is about to use. */
    model_meta_wait(provider, abort_requested, NULL);
    state->started_ms = monotonic_ms();
    /* An abort ends the run before its first request, keeping nothing that needs the effort. */
    if (abort_requested(NULL))
        return 0;

    char *previous_effort = NULL;
    if (agent_session_resync_effort(&state->session, provider, state->session_log,
                                    &previous_effort) &&
        !state->json)
        print_effort_change(previous_effort, state->session.effort);
    free(previous_effort);

    /* A fresh session's file appears with the prompt, so its opening record waits for the first
     * items to name only an id that resumes. Any other id is final now, and a dead stream must
     * stop a resumed run before its pre-send compaction calls the provider. */
    if (state->json && (!state->session_log || session_log_materialized(state->session_log))) {
        emit_json_opening(state);
        if (state->json_errno) {
            hax_err("cannot write --json stream: %s", strerror(state->json_errno));
            return -1;
        }
    }

    /* The metadata wait normally started the catalog refresh already. */
    model_meta_prefetch(provider);
    long stale_days = catalog_stale_days();
    if (stale_days > 0)
        hax_warn("model catalog last refreshed %ld days ago — cost estimates may be stale",
                 stale_days);
    return 0;
}

/* Shape the empty result of a run stopped before its loop for the shared reporting path. */
static void loop_result_stopped(struct agent_loop_result *loop_result,
                                enum agent_loop_outcome outcome)
{
    memset(loop_result, 0, sizeof(*loop_result));
    loop_result->outcome = outcome;
    loop_result->last_context_tokens = -1;
}

/* Append the user's input — the prompt, or the resume decision a promptless run derives from
 * the recorded tail — and drive the continuation loop over it. */
static void run_user_turn(struct oneshot_state *state, const char *prompt, int max_turns,
                          struct agent_loop_result *loop_result)
{
    int continued = 0;
    if (prompt) {
        agent_session_add_user(&state->session, prompt);
    } else {
        switch (agent_session_resume_tail(&state->session)) {
        case AGENT_RESUME_TAIL_MARKED:
            agent_session_add_continuation(&state->session);
            break;
        case AGENT_RESUME_TAIL_USER:
            break;
        case AGENT_RESUME_TAIL_CLEAN:
        case AGENT_RESUME_TAIL_EMPTY: /* start_run rejected it; a fresh seed reads CLEAN */
            continued = 1;
            break;
        }
    }
    /* Persist the triggering prompt before entering a provider call that may not return. */
    agent_flush_logs(state->transcript, state->session_log, state->session.items,
                     state->session.n_items);
    /* The banner already named the id, so a file that could not be created must not pass in
     * silence. */
    if (state->session_log && !session_log_materialized(state->session_log))
        hax_warn("cannot create the session file; this run won't be recorded");
    if (state->json) {
        emit_json_items(state);
        /* A dead stream means nobody is supervising the run: don't launch the provider call.
         * finish_run reports the write error and the nonzero exit. */
        if (state->json_errno) {
            loop_result_stopped(loop_result, AGENT_LOOP_INTERRUPTED);
            return;
        }
    }
    /* A pause requested during startup, or any stop since, ends the run here with the prompt
     * recorded for a promptless resume. */
    enum agent_signal stop = agent_interrupt_signal();
    if (stop != AGENT_SIGNAL_NONE) {
        loop_result_stopped(loop_result, stop == AGENT_SIGNAL_ABORT ? AGENT_LOOP_INTERRUPTED
                                                                    : AGENT_LOOP_PAUSED);
        return;
    }

    struct agent_loop_params loop_params = {
        .session = &state->session,
        .provider = state->provider,
        .tlog = state->transcript,
        .slog = state->session_log,
        .max_turns = max_turns,
        .continued = continued,
        .hooks =
            {
                .user = state,
                .poll = oneshot_poll,
                .checkpoint = loop_checkpoint,
                .compact = auto_compact,
            },
    };
    if (state->json) {
        loop_params.hooks.turn_begin = json_turn_begin;
        loop_params.hooks.tool_seen = json_tool_seen;
    }
    agent_loop_run(&loop_params, loop_result);
}

/* Settle the finished run — records drained, tasks resolved, usage priced — and report its
 * outcome as the answer or the result record. Returns the process exit status. */
static int finish_run(struct oneshot_state *state, const struct agent_loop_result *loop_result,
                      int max_turns)
{
    state->context_tokens = loop_result->last_context_tokens;
    /* The final turn ends with no hook after absorption, so drain its records before task
     * shutdown and the pricing wait below can delay them. */
    if (state->json)
        emit_json_items(state);
    int result = handle_loop_result(state, loop_result, max_turns);
    /* The loop tears down (keepawake) after its last cancellation check, so a stop can land
     * with the outcome already decided. The recorded outcome stands — the work finished — but
     * the exit status must not report success the user cancelled. */
    if (result == 0 && interrupt_abort_requested())
        result = ONESHOT_EXIT_INTERRUPTED;

    agent_finalize_tasks(&state->session, state->transcript, state->session_log);
    /* A run stopped before its first request has no turn to time, and a record would replace the
     * previous turn's duration. */
    if (loop_result->turns > 0)
        session_log_user_turn(state->session_log, monotonic_ms() - state->started_ms);

    /* A short run may finish before the initial catalog fetch can price its usage. */
    struct agent_stats stats;
    agent_stats_collect(&state->session, state->run_from_item, state->run_from_retired,
                        state->provider, &stats);
    if (stats.total.unpriced) {
        catalog_drain(3000);
        agent_stats_collect(&state->session, state->run_from_item, state->run_from_retired,
                            state->provider, &stats);
    }
    int spend_approx = stats.total.spend_estimated;
    double spend = stats.total.spend;
    if (state->json) {
        /* Task finalization may have appended a killed-tasks note after the post-loop drain. */
        emit_json_items(state);
        emit_json_result(state, loop_result, spend, spend_approx);
        /* A terminal Ctrl-C signals the whole pipeline, so after a signal interrupt a dead
         * stream is expected collateral: keep the interrupt's diagnostic and exit status. */
        if (state->json_errno && !interrupt_abort_requested()) {
            hax_err("cannot write --json stream: %s", strerror(state->json_errno));
            result = 1;
        }
    } else {
        print_exit_notes(state, spend, spend_approx);
    }
    return result;
}

/* After the run's provider work the outcome is decided, and shutdown (task finalization, the
 * pricing drain) must not swallow a first Ctrl-C, deliberately even though that makes the final
 * report best-effort under a stop signal. handle_loop_result reads the latch. */
static void end_graceful_window(void)
{
    interrupt_install_fatal_signal_handlers();
    signal(SIGUSR1, SIG_IGN);
}

int oneshot_run(struct provider *provider, const char *prompt, const struct hax_opts *options)
{
    int max_turns = config_int("max_turns");
    struct oneshot_state state = {
        .provider = provider,
        .context_tokens = -1,
        .json = options->json,
    };

    if (start_run(&state, prompt, options) != 0 || settle_selection(&state) != 0) {
        end_graceful_window();
        oneshot_state_destroy(&state);
        return 1;
    }

    /* An abort requested during startup discards the unsent prompt, while a pause leaves it to
     * run_user_turn to record. */
    enum agent_signal startup_stop = agent_interrupt_signal();
    enum agent_signal stop = startup_stop == AGENT_SIGNAL_ABORT ? startup_stop : AGENT_SIGNAL_NONE;
    /* The REPL's compaction before a send: the loop compacts only at seams it reaches itself,
     * so a resumed record over the threshold is compacted here. */
    if (startup_stop == AGENT_SIGNAL_NONE && compact_due(&state.session, state.provider, prompt)) {
        auto_compact(COMPACT_THRESHOLD, &state);
        /* A stop during the compaction cancels the whole send, like the REPL's pre-send
         * transaction. */
        stop = agent_interrupt_signal();
    }

    struct agent_loop_result loop_result;
    if (stop != AGENT_SIGNAL_NONE) {
        /* Nothing is appended and no turn launches. */
        loop_result_stopped(&loop_result, stop == AGENT_SIGNAL_ABORT ? AGENT_LOOP_INTERRUPTED
                                                                     : AGENT_LOOP_PAUSED);
    } else {
        run_user_turn(&state, prompt, max_turns, &loop_result);
    }
    end_graceful_window();

    int result = finish_run(&state, &loop_result, max_turns);
    agent_loop_result_destroy(&loop_result);
    oneshot_state_destroy(&state);
    return result;
}
