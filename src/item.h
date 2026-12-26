/* SPDX-License-Identifier: MIT */
#ifndef HAX_ITEM_H
#define HAX_ITEM_H

#include <stddef.h>

/* Flat, provider-independent conversation records and the payloads they own. Adapters may group
 * adjacent records when their wire format requires compound assistant messages or tool-result
 * blocks. */

enum item_kind {
    ITEM_USER_MESSAGE,
    ITEM_ASSISTANT_MESSAGE,
    ITEM_TOOL_CALL,
    ITEM_TOOL_RESULT,
    /* May carry opaque provider state, displayable text, or both. */
    ITEM_REASONING,
    /* Fieldless marker before each model request; adapters do not serialize it. */
    ITEM_TURN_BOUNDARY,
    /* Usage for the preceding model request; adapters do not serialize it. */
    ITEM_TURN_USAGE,
};

/* Agent-authored provenance cannot be inferred from content because users, models, and tools may
 * reproduce the same marker text. Zero denotes an ordinary, externally authored item. */
enum item_origin {
    ITEM_ORIGIN_NONE = 0,
    ITEM_ORIGIN_COMPACT_SEED, /* synthetic USER_MESSAGE summarizing the history before it */
    ITEM_ORIGIN_CONTINUATION, /* synthetic USER_MESSAGE after an interrupted turn */
    ITEM_ORIGIN_INTERRUPTED,  /* ASSISTANT_MESSAGE or killed tool's TOOL_RESULT cut short */
    ITEM_ORIGIN_SKIPPED,      /* TOOL_RESULT for a call that did not run after an abort */
    ITEM_ORIGIN_REFUSED,      /* TOOL_RESULT for a call disabled by the frontend */
    ITEM_ORIGIN_SUMMARIZED,   /* TOOL_RESULT standing in for separately displayed output */
    ITEM_ORIGIN_TASK_NOTE,    /* synthetic USER_MESSAGE reporting finished background tasks */
    ITEM_ORIGIN_COMPACTION,   /* TURN_USAGE of a summarization request, not an agent turn */
};

/* One inline image carried by an item: base64 payload plus the metadata
 * adapters, display, and persistence need. Dimensions are parsed from the
 * image header at ingestion (0 = unknown). */
struct item_image {
    char *mime;     /* owned MIME type */
    char *data_b64; /* owned base64 payload */
    long width;     /* pixels; 0 = unknown */
    long height;    /* pixels; 0 = unknown */
};

/* Pointer fields are owned by the item and released by item_free. */
struct item {
    enum item_kind kind;
    /* USER_MESSAGE / ASSISTANT_MESSAGE: */
    char *text;
    /* TOOL_CALL / TOOL_RESULT: */
    char *call_id;
    /* TOOL_CALL: */
    char *tool_name;
    char *tool_arguments_json;
    /* TOOL_RESULT: */
    char *output;
    /* TOOL_RESULT: length of a trailing model-only annotation in `output`; user-facing
     * rendering omits it. */
    size_t output_hidden_tail;
    /* TOOL_RESULT: owned image parts attached alongside `output`. */
    struct item_image *images;
    size_t n_images;
    /* REASONING: opaque provider state ready to send back unchanged. */
    char *reasoning_json;
    /* REASONING: human-readable reasoning; an item may carry either form or both. */
    char *reasoning_text;
    /* REASONING: Chat Completions member reasoning_text streamed in; NULL when unknown. */
    char *reasoning_field;
    /* REASONING / TURN_USAGE: source identity. Opaque reasoning may be bound to this exact pair. */
    char *provider;
    char *model;
    enum item_origin origin;
    /* TURN_USAGE: owned accounting payload; NULL for other kinds. */
    struct turn_usage *usage;
    /* Copied from the source session by /fork: context this conversation reads but did not
     * pay for. */
    int inherited;
};

/* Release all fields owned by `item`. The item must not be used afterward. NULL-safe. */
void item_free(struct item *item);

/* Return an allocated one-line text replacement for an image part. */
char *item_image_placeholder(const struct item_image *image);

/* Keeping at most 20 images preserves Anthropic's larger per-image dimension limit. Reserving only
 * 20 MiB of base64 under its 32 MB body limit leaves room for prompts, tools, and text history. */
#define IMAGE_REQUEST_BASE64_BUDGET_BYTES ((size_t)20 * 1024 * 1024)
#define IMAGE_REQUEST_MAX_COUNT           20

size_t items_image_base64_bytes(const struct item *items, size_t n_items);
size_t items_image_count(const struct item *items, size_t n_items);

/* Rough token counts for ordering and budgeting, never exact accounting: four bytes of text per
 * token and a fixed cost per image, since providers bill images by dimensions rather than bytes.
 * An item counts its message text, tool name, arguments, output, and readable reasoning; opaque
 * reasoning state does not tokenize like text and is left out. `text` may be NULL. */
#define ITEM_IMAGE_TOKEN_ESTIMATE 2000L
long bytes_token_estimate(size_t bytes);
long text_token_estimate(const char *text);
long items_token_estimate(const struct item *items, size_t n_items);

/* Index of the newest compaction seed, or 0 when there is none. Compaction summarizes a prefix
 * instead of discarding it, so a request built from `items` starts here, not at 0. */
size_t items_context_floor(const struct item *items, size_t n_items);

/* True for a prompt the user typed: synthetic compaction, continuation, and task-note messages
 * are excluded. This is the unit /undo and /fork count in, in memory and in the session file. */
int item_is_typed_prompt(const struct item *item);

/* Index where a cut keeping the first `keep_user_turns` typed prompts lands: before the next
 * prompt's turn boundary, so the kept tail ends with its own response. Returns n_items when
 * nothing is cut. */
size_t items_user_turn_cut(const struct item *items, size_t n_items, size_t keep_user_turns);

/* Usage reported for one response. Negative values mean unreported. `cached_tokens` and
 * `cache_write_tokens` are normally subsets of `input_tokens`, but providers may report overlapping
 * cache reads and writes; consumers must not assume those categories subtract cleanly. The 1-hour
 * count is a subset of cache writes. `cost` is a provider-reported USD charge, never an
 * estimate. */
struct stream_usage {
    long input_tokens;
    long output_tokens;
    long cached_tokens;
    long cache_write_tokens;
    long cache_write_1h_tokens;
    double cost;
};

/* Display identity for one ITEM_TURN_USAGE record. Labels are stored rather than resolved when
 * rendering because a model label is a provider-instance convention. */
struct turn_provenance {
    /* NULL when the item's wire provider/model already reads the same. */
    char *provider_label;
    char *model_label;
    /* Wire effort sent with the request; kept per turn because it changes how the model answers
     * and can invalidate the prompt cache. */
    char *effort;
    char *served_model; /* NULL unless the response named a model other than the request's */
    char *route;
    char *response_id; /* recorded for correlation; not rendered */
};

/* Accounting payload stored in an ITEM_TURN_USAGE record. Costs are USD; negative values are
 * unknown. Category costs are always estimates. The total prefers an exact provider-reported cost,
 * with `cost_estimated` indicating when it is an estimate instead. */
struct turn_usage {
    struct stream_usage usage;
    long elapsed_ms;            /* wall time of this attempt; -1 = unknown */
    long uncached_input_tokens; /* count priced by cost_input; -1 = unknown */
    /* offset from attempt start to first generated; -1 = unknown */
    long first_token_offset_ms;
    double cost_input;
    double cost_cache_read;
    double cost_cache_write; /* includes the 1-hour surcharge */
    double cost_output;
    double cost_total;
    int cost_estimated;
    long context_limit; /* tokens the request's model accepted; -1 = unknown */
    struct turn_provenance provenance;
};

/* Release `usage` and every field it owns. NULL-safe. */
void turn_usage_free(struct turn_usage *usage);

#endif /* HAX_ITEM_H */
