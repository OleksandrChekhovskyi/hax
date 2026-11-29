/* SPDX-License-Identifier: MIT */
#ifndef HAX_TOOL_SCHEMA_H
#define HAX_TOOL_SCHEMA_H

#include <jansson.h>
#include <stddef.h>

/* One JSON Schema property advertised for a tool. Zeroed optional fields are omitted from the
 * generated schema, so `minimum` cannot express a bound of 0. */
struct tool_param {
    const char *name;
    const char *type;      /* JSON Schema primitive: "string", "integer", "boolean", or "array" */
    const char *item_type; /* element type when `type` is "array" */
    const struct tool_param *item_params; /* when set, elements are objects with these properties */
    size_t n_item_params;
    const char *description;
    int required;
    long minimum;
};

struct tool_def {
    const char *name;
    const char *description;
    const struct tool_param *params;
    size_t n_params;
};

/* Build the JSON Schema object describing a tool's parameters. Returns a new reference the caller
 * owns; never NULL. A tool with no parameters yields a property-less object schema. */
json_t *tool_schema_build(const struct tool_def *def);

#endif /* HAX_TOOL_SCHEMA_H */
