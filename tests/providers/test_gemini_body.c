/* SPDX-License-Identifier: MIT */
#include <jansson.h>
#include <stdlib.h>

#include "harness.h"
#include "provider.h"
#include "tool_schema.h"
#include "providers/gemini_body.h"
#include "providers/wire.h"

static void test_endpoint(void)
{
    char *url = gemini_endpoint("https://example.test/v1beta", "a/b?c");
    EXPECT_STR_EQ(url,
                  "https://example.test/v1beta/models/a%2Fb%3Fc:streamGenerateContent?alt=sse");
    free(url);
}

static void test_tool_history(void)
{
    const struct item items[] = {
        {.kind = ITEM_USER_MESSAGE, .text = "hello"},
        {.kind = ITEM_ASSISTANT_MESSAGE, .text = "before signed"},
        {.kind = ITEM_REASONING,
         .provider = "opencode-zen",
         .model = "neon",
         .reasoning_json =
             "{\"geminiPart\":{\"text\":\"signed\",\"thoughtSignature\":\"textsig\"}}"},
        {.kind = ITEM_REASONING,
         .provider = "opencode-zen",
         .model = "neon",
         .reasoning_json =
             "{\"geminiCall\":\"a\",\"wireId\":\"upstream-a\",\"thoughtSignature\":\"callsig\"}"},
        {.kind = ITEM_TOOL_CALL,
         .call_id = "a",
         .tool_name = "read",
         .tool_arguments_json = "{\"path\":\"a\"}"},
        {.kind = ITEM_TOOL_CALL, .call_id = "b", .tool_name = "read", .tool_arguments_json = "{}"},
        {.kind = ITEM_TURN_USAGE},
        {.kind = ITEM_TOOL_RESULT, .call_id = "a", .output = "result a"},
        {.kind = ITEM_TOOL_RESULT, .call_id = "b", .output = "result b"},
        {.kind = ITEM_TURN_BOUNDARY},
    };
    const struct tool_param params[] = {{.name = "path", .type = "string", .required = 1}};
    const struct tool_def tools[] = {
        {.name = "read", .description = "Read a file", .params = params, .n_params = 1}};
    const struct context ctx = {.system_prompt = "system",
                                .items = items,
                                .n_items = 10,
                                .tools = tools,
                                .n_tools = 1,
                                .effort = "xhigh"};
    const struct wire_body_opts opts = {.max_tokens = 1000, .show_reasoning = 1};
    json_t *body = gemini_build_body(&ctx, "opencode-zen", "neon", &opts);
    json_t *expected = json_loads(
        "{\"systemInstruction\":{\"parts\":[{\"text\":\"system\"}]},"
        "\"contents\":[{\"role\":\"user\",\"parts\":[{\"text\":\"hello\"}]},"
        "{\"role\":\"model\",\"parts\":[{\"text\":\"before \"},"
        "{\"text\":\"signed\",\"thoughtSignature\":\"textsig\"},"
        "{\"functionCall\":{\"name\":\"read\",\"args\":{\"path\":\"a\"},\"id\":\"upstream-a\"},"
        "\"thoughtSignature\":\"callsig\"},{\"functionCall\":{\"name\":\"read\",\"args\":{}}}]},"
        "{\"role\":\"user\",\"parts\":[{\"functionResponse\":{\"name\":\"read\",\"id\":\"upstream-"
        "a\","
        "\"response\":{\"output\":\"result a\"}}},"
        "{\"functionResponse\":{\"name\":\"read\",\"response\":{\"output\":\"result b\"}}}]}],"
        "\"generationConfig\":{\"maxOutputTokens\":1000,"
        "\"thinkingConfig\":{\"thinkingLevel\":\"XHIGH\",\"includeThoughts\":true}},"
        "\"tools\":[{\"functionDeclarations\":[{\"name\":\"read\",\"description\":\"Read a file\","
        "\"parametersJsonSchema\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":"
        "\"string\"}},"
        "\"required\":[\"path\"]}}]}]}",
        0, NULL);
    EXPECT(json_equal(body, expected));
    json_decref(expected);
    json_decref(body);

    body = gemini_build_body(&ctx, "opencode-zen", "other-model", &opts);
    json_t *messages = json_object_get(body, "contents");
    json_t *parts = json_object_get(json_array_get(messages, 1), "parts");
    EXPECT(json_array_size(parts) == 3);
    EXPECT_STR_EQ(json_string_value(json_object_get(json_array_get(parts, 0), "text")),
                  "before signed");
    json_t *call = json_array_get(parts, 1);
    EXPECT_STR_EQ(json_string_value(json_object_get(call, "thoughtSignature")),
                  "skip_thought_signature_validator");
    EXPECT(json_object_get(json_object_get(call, "functionCall"), "id") == NULL);
    json_decref(body);
}

int main(void)
{
    test_endpoint();
    test_tool_history();
    T_REPORT();
}
