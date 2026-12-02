/* SPDX-License-Identifier: MIT */
#include "providers/usage_fetch.h"

#include <jansson.h>
#include <stdlib.h>

#include "busy.h"
#include "terminal/ui.h"
#include "transport/http.h"

#define USAGE_TIMEOUT_S 30

json_t *usage_fetch_json(const char *url, const char *const *headers, const char *provider_label,
                         long explained_status, long *status)
{
    char *body = NULL;
    long response_status = 0;
    struct busy *busy = busy_begin("fetching usage...");
    int request_result = http_get_any_status(url, headers, USAGE_TIMEOUT_S, 0, busy_tick, NULL,
                                             &body, &response_status);
    int cancelled = busy_end(busy);
    if (status)
        *status = cancelled ? 0 : response_status;

    json_t *root = NULL;
    if (cancelled)
        goto out;
    if (request_result == 0 && explained_status && response_status == explained_status) {
        root = body ? json_loads(body, 0, NULL) : NULL;
        goto out;
    }
    if (request_result != 0 || response_status < 200 || response_status >= 300 || !body) {
        if (response_status == 401)
            ui_error("%s rejected the configured API key (401)", provider_label);
        else
            ui_error("failed to fetch usage from %s", url);
        goto out;
    }

    json_error_t error;
    root = json_loads(body, 0, &error);
    if (!root)
        ui_error("usage response is not valid JSON: %s", error.text);

out:
    free(body);
    return root;
}
