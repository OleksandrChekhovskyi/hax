/* SPDX-License-Identifier: MIT */
#include <jansson.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "harness.h"
#include "loopback.h"
#include "output.h"
#include "provider.h"
#include "xalloc.h"
#include "providers/opencode.h"
#include "providers/registry.h"
#include "providers/usage_render.h"

#define WINDOWS_MAX 8

static size_t parse(const char *body, struct usage_window *windows, size_t max, json_t **root)
{
    *root = json_loads(body, 0, NULL);
    EXPECT(*root != NULL);
    if (!*root)
        return 0;
    return opencode_usage_parse(*root, windows, max);
}

static void test_live_response_shape(void)
{
    struct usage_window windows[WINDOWS_MAX];
    json_t *root;
    size_t n = parse("{\"usage\":{"
                     "\"rolling\":{\"status\":\"ok\",\"percent\":5,"
                     "\"resetsAt\":\"2026-08-21T21:14:51.969Z\"},"
                     "\"weekly\":{\"status\":\"ok\",\"percent\":54,"
                     "\"resetsAt\":\"2026-08-24T00:00:00.969Z\"},"
                     "\"monthly\":{\"status\":\"ok\",\"percent\":27,"
                     "\"resetsAt\":\"2026-09-19T13:32:19.969Z\"}}}",
                     windows, WINDOWS_MAX, &root);

    EXPECT(n == 3);
    EXPECT_STR_EQ(windows[0].label, "rolling");
    EXPECT(windows[0].used_percent == 5);
    EXPECT(windows[0].reset_at == 1787346891);
    EXPECT(windows[0].note == NULL);
    EXPECT_STR_EQ(windows[1].label, "weekly");
    EXPECT(windows[1].used_percent == 54);
    EXPECT(windows[1].reset_at == 1787529600);
    EXPECT_STR_EQ(windows[2].label, "monthly");
    EXPECT(windows[2].reset_at == 1789824739);
    json_decref(root);
}

static void test_non_ok_status_becomes_note(void)
{
    struct usage_window windows[WINDOWS_MAX];
    json_t *root;
    size_t n = parse("{\"usage\":{\"weekly\":{\"status\":\"limited\",\"percent\":100,"
                     "\"resetsAt\":\"2026-08-24T00:00:00Z\"}}}",
                     windows, WINDOWS_MAX, &root);

    EXPECT(n == 1);
    EXPECT_STR_EQ(windows[0].note, "limited");
    json_decref(root);
}

static void test_malformed_windows_skipped(void)
{
    struct usage_window windows[WINDOWS_MAX];
    json_t *root;
    size_t n = parse("{\"usage\":{"
                     "\"no_percent\":{\"resetsAt\":\"2026-08-24T00:00:00Z\"},"
                     "\"no_reset\":{\"percent\":5},"
                     "\"reset_not_utc\":{\"percent\":5,\"resetsAt\":\"2026-08-24T00:00:00+02:00\"},"
                     "\"reset_garbage\":{\"percent\":5,\"resetsAt\":\"tomorrow\"},"
                     "\"day_overflow\":{\"percent\":5,\"resetsAt\":\"2026-02-31T00:00:00Z\"},"
                     "\"nonleap_feb29\":{\"percent\":5,\"resetsAt\":\"2100-02-29T00:00:00Z\"},"
                     "\"empty_fraction\":{\"percent\":5,\"resetsAt\":\"2026-08-24T00:00:00.Z\"},"
                     "\"not_object\":42,"
                     "\"good\":{\"percent\":5,\"resetsAt\":\"2026-08-24T00:00:00Z\"}}}",
                     windows, WINDOWS_MAX, &root);

    EXPECT(n == 1);
    EXPECT_STR_EQ(windows[0].label, "good");
    json_decref(root);
}

static void test_unexpected_roots_yield_nothing(void)
{
    struct usage_window windows[WINDOWS_MAX];
    json_t *root;

    size_t n = parse("{\"error\":\"nope\"}", windows, WINDOWS_MAX, &root);
    EXPECT(n == 0);
    json_decref(root);

    n = parse("{\"usage\":[]}", windows, WINDOWS_MAX, &root);
    EXPECT(n == 0);
    json_decref(root);
}

static void test_window_count_capped(void)
{
    struct usage_window windows[2];
    json_t *root;
    size_t n = parse("{\"usage\":{"
                     "\"a\":{\"percent\":1,\"resetsAt\":\"2026-08-24T00:00:00Z\"},"
                     "\"b\":{\"percent\":2,\"resetsAt\":\"2026-08-24T00:00:00Z\"},"
                     "\"c\":{\"percent\":3,\"resetsAt\":\"2026-08-24T00:00:00Z\"}}}",
                     windows, 2, &root);

    EXPECT(n == 2);
    EXPECT_STR_EQ(windows[1].label, "b");
    json_decref(root);
}

static void test_timestamp_conversion(void)
{
    struct usage_window windows[WINDOWS_MAX];
    json_t *root;
    size_t n = parse("{\"usage\":{"
                     "\"epoch\":{\"percent\":0,\"resetsAt\":\"1970-01-01T00:00:00Z\"},"
                     "\"leap\":{\"percent\":0,\"resetsAt\":\"2000-02-29T12:00:00Z\"}}}",
                     windows, WINDOWS_MAX, &root);

    EXPECT(n == 2);
    EXPECT(windows[0].reset_at == 0);
    EXPECT(windows[1].reset_at == 951825600);
    json_decref(root);
}

struct usage_call {
    struct provider *provider;
    int result;
};

static void query_usage(void *user)
{
    struct usage_call *call = user;
    call->result = opencode_go_query_usage(call->provider);
}

/* Query opencode-go against a server answering 403 with `body`; returns the hook's result and
 * hands out what it printed. */
static int query_forbidden(const char *body, char **output)
{
    struct loopback server = {0};
    char *response = xasprintf("HTTP/1.1 403 Forbidden\r\nContent-Length: %zu\r\n"
                               "Connection: close\r\n\r\n%s",
                               strlen(body), body);
    server.response = response;
    *output = NULL;
    int port = loopback_start(&server);
    EXPECT(port > 0);
    if (port <= 0) {
        free(response);
        return -2;
    }

    char base_url[64];
    snprintf(base_url, sizeof(base_url), "http://127.0.0.1:%d", port);
    config_set_override("providers.opencode-go.base_url", base_url);
    config_set_override("providers.opencode-go.api_key", "sk-zen");
    struct usage_call call = {.provider =
                                  provider_construct_unwarmed(provider_find("opencode-go"))};
    EXPECT(call.provider != NULL);
    if (call.provider) {
        *output = t_capture_stdout(query_usage, &call);
        call.provider->destroy(call.provider);
    }
    config_set_override("providers.opencode-go.api_key", NULL);
    config_set_override("providers.opencode-go.base_url", NULL);
    loopback_stop(&server);
    free(response);
    return call.provider ? call.result : -2;
}

/* A key without a Go subscription is reported as such, and is not a failed report. */
static void test_missing_subscription_is_a_report(void)
{
    char *output = NULL;
    int result = query_forbidden("{\"type\":\"error\",\"error\":{\"type\":\"EntitlementError\","
                                 "\"message\":\"OpenCode Go subscription required.\"}}",
                                 &output);
    EXPECT(result == 0);
    if (output)
        EXPECT_STR_EQ(output, "opencode-go\n  no OpenCode Go subscription on this key\n");
    free(output);
}

/* Any other 403, such as a proxy's page, fails the fetch. */
static void test_other_forbidden_response_fails(void)
{
    char *output = NULL;
    int result = query_forbidden("<html>Forbidden</html>", &output);
    EXPECT(result == -1);
    if (output)
        EXPECT(strstr(output, "failed to fetch usage from http://127.0.0.1:") != NULL);
    free(output);
}

int main(void)
{
    test_live_response_shape();
    test_non_ok_status_becomes_note();
    test_malformed_windows_skipped();
    test_unexpected_roots_yield_nothing();
    test_window_count_capped();
    test_timestamp_conversion();
    test_missing_subscription_is_a_report();
    test_other_forbidden_response_fails();
    T_REPORT();
}
