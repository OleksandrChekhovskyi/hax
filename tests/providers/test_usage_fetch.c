/* SPDX-License-Identifier: MIT */
#include <jansson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "harness.h"
#include "loopback.h"
#include "output.h"
#include "providers/usage_fetch.h"

#define FORBIDDEN_RESPONSE                                                                         \
    "HTTP/1.1 403 Forbidden\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}"

struct fetch_call {
    const char *url;
    long explained_status;
    long status;
    json_t *root;
};

static void fetch(void *user)
{
    struct fetch_call *call = user;
    call->root = usage_fetch_json(call->url, NULL, "test", call->explained_status, &call->status);
}

/* Fetch from a server answering 403 and return what the fetch printed. */
static char *fetch_forbidden(struct fetch_call *call)
{
    struct loopback server = {.response = FORBIDDEN_RESPONSE};
    int port = loopback_start(&server);
    EXPECT(port > 0);
    if (port <= 0)
        return NULL;

    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%d/usage", port);
    call->url = url;
    char *output = t_capture_stdout(fetch, call);
    loopback_stop(&server);
    return output;
}

/* The caller receives the explained response's body to classify. */
static void test_explained_status_is_left_to_the_caller(void)
{
    struct fetch_call call = {.explained_status = 403};
    char *output = fetch_forbidden(&call);
    EXPECT(json_is_object(call.root));
    json_decref(call.root);
    EXPECT(call.status == 403);
    if (output)
        EXPECT_STR_EQ(output, "");
    free(output);
}

static void test_unexplained_status_is_reported(void)
{
    struct fetch_call call = {0};
    char *output = fetch_forbidden(&call);
    EXPECT(call.root == NULL);
    EXPECT(call.status == 403);
    if (output)
        EXPECT(strstr(output, "failed to fetch usage from http://127.0.0.1:") != NULL);
    free(output);
}

int main(void)
{
    test_explained_status_is_left_to_the_caller();
    test_unexplained_status_is_reported();
    T_REPORT();
}
