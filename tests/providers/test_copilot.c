/* SPDX-License-Identifier: MIT */
#include <jansson.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "harness.h"
#include "item.h"
#include "loopback.h"
#include "provider.h"
#include "xalloc.h"
#include "providers/copilot.h"
#include "providers/registry.h"

static void test_account_url(void)
{
    const char *const urls[] = {
        "https://api.business.githubcopilot.com/",
        "https://api.enterprise.githubcopilot.com",
        "http://api.githubcopilot.com",
        "https://api.githubcopilot.com.evil.invalid",
        "https://api.githubcopilot.com@evil.invalid",
        "https://api.githubcopilot.com:8080",
        "https://api.githubcopilot.com/path",
        "https://api.githubcopilot.com?evil=1",
    };
    for (size_t i = 0; i < sizeof(urls) / sizeof(urls[0]); i++) {
        json_t *reply =
            json_pack("{s:{s:{s:{s:s}}}}", "data", "viewer", "copilotEndpoints", "api", urls[i]);
        char *url = copilot_parse_account_url(reply);
        if (i == 0)
            EXPECT_STR_EQ(url, "https://api.business.githubcopilot.com");
        else if (i == 1)
            EXPECT_STR_EQ(url, urls[i]);
        else
            EXPECT(url == NULL);
        free(url);
        json_decref(reply);
    }
}

static int ignore_event(const struct stream_event *event, void *user)
{
    (void)event;
    (void)user;
    return 0;
}

static const char MODELS[] =
    "{\"data\":["
    "{\"id\":\"disabled\",\"capabilities\":{\"type\":\"chat\"},"
    "\"policy\":{\"state\":\"disabled\"}},"
    "{\"id\":\"embed\",\"capabilities\":{\"type\":\"embeddings\"}},"
    "{\"id\":\"unsupported\",\"capabilities\":{\"type\":\"chat\"},"
    "\"supported_endpoints\":[\"/other\"]},"
    "{\"id\":\"claude\",\"capabilities\":{\"type\":\"chat\","
    "\"limits\":{\"max_output_tokens\":123},\"supports\":{\"vision\":true}},"
    "\"supported_endpoints\":[\"/chat/completions\",\"/v1/messages\"]}]}";

static void test_probe_filters_listed_ids(void)
{
    struct provider_def def = *provider_find("github-copilot");
    def.resolve_account_url = NULL;
    struct provider *provider = provider_construct_unwarmed(&def);
    EXPECT(provider != NULL);
    if (!provider)
        return;

    struct model_probe probe = {0};
    EXPECT(provider->probe_model(provider, NULL, &probe) == 0);
    struct model_info info;
    model_info_init(&info);
    char **ids = NULL;
    model_probe_parse(&probe, MODELS, NULL, &info, &ids);
    size_t count = string_array_count((const char *const *)ids);
    EXPECT(count == 1);
    if (count == 1)
        EXPECT_STR_EQ(ids[0], "claude");
    string_array_free(ids);
    model_info_clear(&info);
    model_probe_clear(&probe);
    provider->destroy(provider);
}

static void test_models_and_messages_request(void)
{
    static const char EVENTS[] =
        "data: {\"type\":\"message_start\",\"message\":{\"usage\":{\"input_tokens\":1}}}\n\n"
        "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},"
        "\"usage\":{\"output_tokens\":1}}\n\n"
        "data: {\"type\":\"message_stop\"}\n\n";
    char *reply = xasprintf("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                            "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                            strlen(EVENTS), EVENTS);
    struct loopback server = {.responses = {NULL, reply}, .n_requests = 3};
    int port = loopback_listen(&server);
    EXPECT(port > 0);
    if (port <= 0)
        goto out_reply;

    char base_url[64];
    snprintf(base_url, sizeof(base_url), "http://127.0.0.1:%d", port);
    struct provider_def def = *provider_find("github-copilot");
    def.resolve_account_url = NULL;
    def.base_url = base_url;
    struct provider *provider = provider_construct_unwarmed(&def);
    EXPECT(provider != NULL);
    if (!provider)
        goto out_server;

    loopback_reply_ok(&server, 0, MODELS);
    loopback_reply_ok(&server, 2, MODELS);
    int serving = loopback_serve(&server);
    EXPECT(serving == 0);
    if (serving != 0)
        goto out_provider;

    struct item items[] = {{.kind = ITEM_USER_MESSAGE, .text = "hello"}};
    struct context context = {.items = items, .n_items = 1};
    EXPECT(provider->stream(provider, &context, "claude", ignore_event, NULL, NULL, NULL) == 0);

    struct model_info *models = NULL;
    size_t count = 0;
    char *error = NULL;
    EXPECT(provider->list_models(provider, &models, &count, &error, NULL, NULL) == 0);
    EXPECT(count == 1);
    if (count == 1) {
        EXPECT_STR_EQ(models[0].id, "claude");
        EXPECT(models[0].max_output == 123);
        EXPECT(models[0].image_input == PROVIDER_CAP_YES);
    }
    model_info_free(models, count);
    free(error);

out_provider:
    provider->destroy(provider);
out_server:
    loopback_stop(&server);
    EXPECT(strstr(server.requests[0], "GET /models HTTP/") != NULL);
    EXPECT(strstr(server.requests[0], "Authorization: Bearer test-token\r\n") != NULL);
    EXPECT(strstr(server.requests[1], "POST /v1/messages HTTP/") != NULL);
    EXPECT(strstr(server.requests[1], "Authorization: Bearer test-token\r\n") != NULL);
    EXPECT(strstr(server.requests[1], "anthropic-version: ") != NULL);
    EXPECT(strstr(server.requests[1], "x-api-key:") == NULL);
    EXPECT(strstr(server.requests[1], "\"max_tokens\":123") != NULL);
out_reply:
    free(reply);
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    setenv("COPILOT_GITHUB_TOKEN", "test-token", 1);
    test_account_url();
    test_probe_filters_listed_ids();
    test_models_and_messages_request();
    T_REPORT();
}
