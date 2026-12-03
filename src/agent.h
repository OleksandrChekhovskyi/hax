/* SPDX-License-Identifier: MIT */
#ifndef HAX_AGENT_H
#define HAX_AGENT_H

/* Interactive frontend for running and mutating an agent REPL session. */

#include "agent_core.h"
#include "compact.h"
#include "provider.h"

struct transcript_log;
struct session_log;
struct render_ctx;

/* Why an incomplete user turn can be resumed from the prompt. */
enum agent_resume_reason {
    AGENT_RESUME_NONE = 0,
    AGENT_RESUME_PAUSED,
    AGENT_RESUME_MAX_TURNS,
    AGENT_RESUME_INTERRUPTED,
    AGENT_RESUME_ERROR,
};

/* How agent_apply_settings confirms a selection. */
enum apply_announce {
    APPLY_SILENT,
    /* A whole selection set at once, as by a preset or the pickers, redraws the banner before the
     * conversation starts, like startup; mid-conversation a banner would imply a reset. */
    APPLY_BANNER_WHEN_EMPTY,
    /* A single typed change prints one "switched to" line even before the conversation starts. */
    APPLY_SWITCH_LINE,
};

struct agent_state;

/* State transitions that slash commands and selectors request from the REPL; agent_run supplies
 * the agent_* functions below. */
struct agent_ops {
    void (*new_conversation)(struct agent_state *state);
    void (*resume_session)(struct agent_state *state, const char *path);
    int (*compact)(struct agent_state *state, const char *instructions, enum compact_reason reason);
    void (*undo)(struct agent_state *state, size_t turn_index);
    void (*fork_conversation)(struct agent_state *state, size_t turn_index);
    void (*apply_settings)(struct agent_state *state, struct provider *provider,
                           enum apply_announce announce);
    void (*display_refresh)(struct agent_state *state);
};

/* Live interactive state shared by the REPL and its command handlers. */
struct agent_state {
    const struct agent_ops *ops;
    struct agent_session *session;
    struct provider *provider; /* owned live provider; replacement destroys the previous one */
    struct transcript_log *transcript;
    struct session_log *session_log; /* NULL when session recording is disabled or unavailable */
    struct render_ctx *render;
    char *pending_recall;  /* owned prompt to add to editor recall after a slash command */
    char *pending_preseed; /* owned text to seed into the next prompt */
    enum agent_resume_reason resume_reason;
};

/* Run the interactive REPL. A provider switch destroys the old provider and updates *provider_io.
 * The caller retains ownership of the provider left in *provider_io on return. */
int agent_run(struct provider **provider_io, const struct hax_opts *options);

/* Reset conversation history, logs, tracked temporary files, and per-conversation statistics.
 * Background tasks are resolved in the outgoing record and stopped. */
void agent_new_conversation(struct agent_state *state);

/* Replace the live conversation with `path` and continue recording there, resolving and
 * stopping the current conversation's background tasks. A load failure is reported and leaves
 * the current conversation unchanged, its tasks still running. */
void agent_resume_session(struct agent_state *state, const char *path);

/* Count typed user prompts; synthetic compaction and continuation messages are excluded. */
size_t agent_user_turn_count(const struct agent_session *session);

/* Return borrowed prompt text for a zero-based user turn, or NULL when out of range. */
const char *agent_user_turn_text(const struct agent_session *session, size_t turn_index);

/* Revert history and logs to before `turn_index`, staging its prompt for editor recall. The caller
 * must pass an existing user turn. A log truncation failure leaves the conversation unchanged. */
void agent_undo(struct agent_state *state, size_t turn_index);

/* Branch before `turn_index`; an index equal to the turn count clones the whole conversation.
 * Requires a materialized session log. Failure leaves the live conversation and original branch
 * unchanged. */
void agent_fork(struct agent_state *state, size_t turn_index);

/* Re-resolve the session against `provider`, which transfers into `state` when distinct from the
 * live provider. A provider without a configured or default model leaves the model unset until
 * /model chooses one. */
void agent_apply_settings(struct agent_state *state, struct provider *provider,
                          enum apply_announce announce);

/* Rebuild display settings between provider streams, and apply a changed program_status. */
void agent_display_refresh(struct agent_state *state);

/* Compact the conversation on its own: watch for Esc, append a summary seed that stands in for
 * the older history, and hide the "compacting..." spinner when done. `instructions` may be NULL.
 * Only COMPACT_MANUAL reports a compaction that cannot start. One Esc cancels only before the
 * summary starts streaming and otherwise stays latched for the caller; a second cancels. Returns 1
 * only when a seed was appended. */
int agent_compact(struct agent_state *state, const char *instructions, enum compact_reason reason);

#endif /* HAX_AGENT_H */
