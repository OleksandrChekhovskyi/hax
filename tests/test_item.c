/* SPDX-License-Identifier: MIT */
#include <stdlib.h>
#include <string.h>

#include "harness.h"
#include "item.h"
#include "xalloc.h"

static struct item make_image_item(size_t base64_bytes)
{
    struct item_image *image = xcalloc(1, sizeof(*image));
    image->mime = xstrdup("image/png");
    image->data_b64 = xmalloc(base64_bytes + 1);
    memset(image->data_b64, 'A', base64_bytes);
    image->data_b64[base64_bytes] = '\0';
    return (struct item){.kind = ITEM_TOOL_RESULT, .images = image, .n_images = 1};
}

static void test_item_image_totals(void)
{
    struct item items[] = {make_image_item(1000),
                           {.kind = ITEM_USER_MESSAGE},
                           make_image_item(2500),
                           {.kind = ITEM_ASSISTANT_MESSAGE}};

    EXPECT(items_image_base64_bytes(items, 4) == 3500);
    EXPECT(items_image_count(items, 4) == 2);

    struct item no_images[] = {{.kind = ITEM_USER_MESSAGE}, {.kind = ITEM_ASSISTANT_MESSAGE}};
    EXPECT(items_image_base64_bytes(no_images, 2) == 0);
    EXPECT(items_image_count(no_images, 2) == 0);

    for (size_t i = 0; i < 4; i++)
        item_free(&items[i]);
}

static void test_token_estimate(void)
{
    EXPECT(text_token_estimate(NULL) == 0);
    EXPECT(text_token_estimate("") == 0);
    EXPECT(text_token_estimate("abcd") == 1);
    EXPECT(text_token_estimate("abcde") == 2);

    /* Bytes add up across fields and items before rounding; opaque reasoning and boundaries are
     * free, and an image costs the same however large its payload. */
    struct item items[] = {
        {.kind = ITEM_TOOL_CALL, .tool_name = "read", .tool_arguments_json = "{\"p\":1}"},
        {.kind = ITEM_REASONING, .reasoning_text = "hmm", .reasoning_json = "{\"opaque\":1}"},
        {.kind = ITEM_TURN_BOUNDARY},
        {.kind = ITEM_TOOL_RESULT, .output = "ok"},
    };
    EXPECT(items_token_estimate(items, 4) == 4); /* 4 + 7 + 3 + 2 = 16 bytes */
    EXPECT(items_token_estimate(NULL, 0) == 0);

    struct item image = make_image_item(1000000);
    EXPECT(items_token_estimate(&image, 1) == ITEM_IMAGE_TOKEN_ESTIMATE);
    item_free(&image);
}

static void test_item_image_placeholder(void)
{
    struct item_image image = {
        .mime = "image/png",
        .data_b64 = "AAAA",
        .width = 640,
        .height = 480,
    };
    char *placeholder = item_image_placeholder(&image);
    EXPECT_STR_EQ(placeholder, "[image: image/png, 640x480, 3 bytes]");
    free(placeholder);

    memset(&image, 0, sizeof(image));
    placeholder = item_image_placeholder(&image);
    EXPECT_STR_EQ(placeholder, "[image: image, 0 bytes]");
    free(placeholder);
}

static void test_item_free(void)
{
    struct item item = make_image_item(4);
    item.text = xstrdup("text");
    item.call_id = xstrdup("call");
    item.tool_name = xstrdup("read");
    item.tool_arguments_json = xstrdup("{}");
    item.output = xstrdup("output");
    item.reasoning_json = xstrdup("{}");
    item.reasoning_text = xstrdup("reasoning");
    item.provider = xstrdup("provider");
    item.model = xstrdup("model");
    item.usage = xcalloc(1, sizeof(*item.usage));

    item_free(&item);
    item_free(NULL);
}

int main(void)
{
    test_item_image_totals();
    test_token_estimate();
    test_item_image_placeholder();
    test_item_free();
    T_REPORT();
}
