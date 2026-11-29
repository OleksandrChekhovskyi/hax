/* SPDX-License-Identifier: MIT */
#include <errno.h>
#include <jansson.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "buf.h"
#include "tool.h"
#include "tool_schema.h"
#include "xalloc.h"
#include "system/fs.h"
#include "system/path.h"
#include "tools/output_cap.h"
#include "tools/path_preprocess.h"

#define EDIT_READ_CAP   (4 * 1024 * 1024)
#define EDIT_RESULT_CAP (4 * EDIT_READ_CAP)
#define EDIT_SHAPE      "{\"old_string\": ..., \"new_string\": ...}"

static size_t count_occurrences(const char *content, size_t content_len, const char *search,
                                size_t search_len)
{
    if (search_len == 0 || search_len > content_len)
        return 0;

    size_t count = 0;
    size_t offset = 0;
    while (offset + search_len <= content_len) {
        if (memcmp(content + offset, search, search_len) == 0) {
            count++;
            offset += search_len;
        } else {
            offset++;
        }
    }
    return count;
}

static char *replace_occurrences(const char *content, size_t content_len, const char *search,
                                 size_t search_len, const char *replacement, size_t replacement_len,
                                 size_t *result_len)
{
    struct buf result;
    buf_init(&result);

    size_t offset = 0;
    size_t unchanged_start = 0;
    while (offset + search_len <= content_len) {
        if (memcmp(content + offset, search, search_len) != 0) {
            offset++;
            continue;
        }

        buf_append(&result, content + unchanged_start, offset - unchanged_start);
        buf_append(&result, replacement, replacement_len);
        offset += search_len;
        unchanged_start = offset;
    }
    buf_append(&result, content + unchanged_start, content_len - unchanged_start);

    *result_len = result.len;
    return result.data ? buf_steal(&result) : xstrdup("");
}

static const char *json_type_name(const json_t *value)
{
    switch (json_typeof(value)) {
    case JSON_OBJECT:
        return "an object";
    case JSON_ARRAY:
        return "an array";
    case JSON_STRING:
        return "a string";
    case JSON_INTEGER:
    case JSON_REAL:
        return "a number";
    case JSON_TRUE:
    case JSON_FALSE:
        return "a boolean";
    default:
        return "null";
    }
}

/* Apply the call's `index`th edit to `*content`, replacing it on success. Returns NULL, or an
 * allocated error that leaves `*content` as it was. */
static char *apply_edit(json_t *edit, size_t index, const char *path, char **content,
                        size_t *content_len)
{
    if (!json_is_object(edit))
        return xasprintf("must be an object like " EDIT_SHAPE ", not %s", json_type_name(edit));
    json_t *old_string_json = json_object_get(edit, "old_string");
    json_t *new_string_json = json_object_get(edit, "new_string");
    if (!json_is_string(old_string_json))
        return xstrdup("missing 'old_string'");
    if (!json_is_string(new_string_json))
        return xstrdup("missing 'new_string'");
    json_t *replace_all = json_object_get(edit, "replace_all");
    if (replace_all && !json_is_boolean(replace_all))
        return xstrdup("'replace_all' must be true or false");

    const char *old_string = json_string_value(old_string_json);
    size_t old_string_len = json_string_length(old_string_json);
    const char *new_string = json_string_value(new_string_json);
    size_t new_string_len = json_string_length(new_string_json);

    if (old_string_len == 0)
        return xstrdup("'old_string' must be non-empty");

    size_t match_count = count_occurrences(*content, *content_len, old_string, old_string_len);
    if (match_count == 0)
        return xasprintf("'old_string' not found in file%s",
                         index ? " after the earlier edits" : "");
    if (match_count > 1 && !json_is_true(replace_all))
        return xasprintf("'old_string' matches %zu places in %s — provide more context to "
                         "disambiguate, or set replace_all=true",
                         match_count, path);

    /* Bound every step, not only the file read: chained replace_all edits multiply its size. */
    size_t growth = new_string_len > old_string_len ? new_string_len - old_string_len : 0;
    if (growth && match_count > (EDIT_RESULT_CAP - *content_len) / growth)
        return xasprintf("the result would be larger than %d bytes", EDIT_RESULT_CAP);

    size_t updated_len = 0;
    char *updated = replace_occurrences(*content, *content_len, old_string, old_string_len,
                                        new_string, new_string_len, &updated_len);
    free(*content);
    *content = updated;
    *content_len = updated_len;
    return NULL;
}

static char *run(const char *args_json, struct tool_run_ctx *ctx)
{
    (void)ctx;
    json_error_t json_error;
    json_t *root = json_loads(args_json ? args_json : "{}", 0, &json_error);
    if (!root)
        return xasprintf("invalid arguments: %s", json_error.text);

    char *result = NULL;
    char *path = NULL;
    char *content = NULL;
    json_t *single = NULL;

    const char *raw_path = json_string_value(json_object_get(root, "path"));
    json_t *edits = json_object_get(root, "edits");
    int has_single = json_object_get(root, "old_string") || json_object_get(root, "new_string");

    if (!raw_path || !*raw_path) {
        result = xstrdup("missing 'path' argument");
        goto out;
    }
    if (edits && has_single) {
        result = xstrdup("pass either 'old_string' and 'new_string' or 'edits', not both");
        goto out;
    }
    if (edits && json_object_get(root, "replace_all")) {
        result = xstrdup("put 'replace_all' inside each of 'edits' that needs it");
        goto out;
    }
    if (has_single) {
        edits = single = json_array();
        json_array_append(single, root);
    }
    if (!edits) {
        result = xstrdup("missing 'old_string' and 'new_string', or 'edits'");
        goto out;
    }
    if (!json_is_array(edits)) {
        result = xasprintf("'edits' must be an array of " EDIT_SHAPE " objects, not %s",
                           json_type_name(edits));
        goto out;
    }
    if (json_array_size(edits) == 0) {
        result = xstrdup("'edits' must hold at least one edit");
        goto out;
    }

    path = path_expand_home(raw_path);

    /* Avoid blocking on FIFOs and replacing special files with regular files. */
    struct stat st;
    if (stat(path, &st) == 0 && !S_ISREG(st.st_mode)) {
        result = xasprintf("%s exists but is not a regular file", path);
        goto out;
    }

    size_t content_len = 0;
    int truncated = 0;
    content = fs_read_file_capped(path, EDIT_READ_CAP, &content_len, &truncated);
    if (!content) {
        result = xasprintf("error reading %s: %s", path, strerror(errno));
        goto out;
    }
    if (truncated) {
        result =
            xasprintf("file %s is larger than %d bytes — refusing to edit", path, EDIT_READ_CAP);
        goto out;
    }

    size_t index;
    json_t *edit;
    json_array_foreach(edits, index, edit)
    {
        char *error = apply_edit(edit, index, path, &content, &content_len);
        if (error) {
            if (single) {
                result = error;
            } else {
                result = xasprintf("edits[%zu]: %s%s", index, error,
                                   json_array_size(edits) > 1 ? "; no edits were applied" : "");
                free(error);
            }
            goto out;
        }
    }

    char *error = NULL;
    result = fs_write_with_diff(path, content, content_len, &error, NULL);
    if (error) {
        free(result);
        result = error;
    } else if (!*result) {
        free(result);
        result = xasprintf("the edits leave %s unchanged", path);
    }

out:
    free(content);
    free(path);
    json_decref(single);
    json_decref(root);
    return result;
}

static const char EDIT_DESCRIPTION[] =
    "Replace exact strings in a file: one with `old_string` and `new_string`, or several with "
    "`edits`, which apply in order, each to the result of the ones before it, and together: if any "
    "fails, the file is left unchanged. Make every change to one file in one call. Each "
    "`old_string` must match a byte sequence in the file exactly once unless its `replace_all` is "
    "true; keep it short but unique, and merge changes to nearby lines into one edit. The `read` "
    "tool prefixes each line with a line number and a " READ_LINE_DELIM " arrow for display; that "
    "prefix is NOT part of the file on disk, so do not include it in `old_string` or `new_string`. "
    "Returns a unified diff of the change.";

static const struct tool_param EDIT_ITEM_PARAMS[] = {
    {.name = "old_string",
     .type = "string",
     .required = 1,
     .description = "Exact text to find. Must be unique unless replace_all is set."},
    {.name = "new_string", .type = "string", .required = 1, .description = "Replacement text."},
    {.name = "replace_all",
     .type = "boolean",
     .description = "Replace every occurrence instead of requiring uniqueness."},
};

static const struct tool_param EDIT_PARAMS[] = {
    {.name = "path", .type = "string", .required = 1, .description = "Path to the file."},
    {.name = "old_string",
     .type = "string",
     .description = "Exact text to find, for a single edit. Must be unique unless replace_all is "
                    "set."},
    {.name = "new_string", .type = "string", .description = "Replacement text, for a single edit."},
    {.name = "replace_all",
     .type = "boolean",
     .description = "Replace every occurrence instead of requiring uniqueness."},
    {.name = "edits",
     .type = "array",
     .item_params = EDIT_ITEM_PARAMS,
     .n_item_params = sizeof(EDIT_ITEM_PARAMS) / sizeof(EDIT_ITEM_PARAMS[0]),
     .description = "Several replacements to make in order, instead of old_string and "
                    "new_string."},
};

const struct tool TOOL_EDIT = {
    .def = {.name = "edit",
            .description = EDIT_DESCRIPTION,
            .params = EDIT_PARAMS,
            .n_params = sizeof(EDIT_PARAMS) / sizeof(EDIT_PARAMS[0])},
    .run = run,
    .preprocess_args = tool_relativize_path_args,
    .display = {.arg_name = "path", .output_style = TOOL_OUTPUT_UNIFIED_DIFF},
};
