/* SPDX-License-Identifier: MIT */
#include <jansson.h>

#include "harness.h"
#include "provider.h"
#include "turn.h"
#include "providers/gemini_events.h"
#include "transport/api_error.h"

struct capture {
    struct turn turn;
    int done;
    int errors;
    enum api_error_kind error_kind;
};

static int capture_event(const struct stream_event *event, void *user)
{
    struct capture *capture = user;
    turn_consume(&capture->turn, event);
    if (event->kind == EV_DONE) {
        capture->done++;
        EXPECT_STR_EQ(event->u.done.stop_reason, "tool_calls");
        EXPECT_STR_EQ(event->u.done.response.id, "request-id");
    } else if (event->kind == EV_ERROR) {
        capture->errors++;
        capture->error_kind =
            api_error_classify(0, event->u.error.code, event->u.error.detail, NULL);
    }
    return 0;
}

static void test_streamed_tool_call(void)
{
    struct capture capture = {0};
    turn_init(&capture.turn);
    struct gemini_events parser;
    gemini_events_init(&parser, capture_event, &capture);
    gemini_events_feed(
        &parser,
        "{\"responseId\":\"request-id\",\"candidates\":[{\"content\":{\"parts\":["
        "{\"text\":\"Thinking\",\"thought\":true,\"thoughtSignature\":\"thoughtsig\"},"
        "{\"text\":\"Reading\"},"
        "{\"functionCall\":{\"name\":\"read\",\"id\":\"wire-id\",\"args\":{\"path\":\"a\"}},"
        "\"thoughtSignature\":\"callsig\"}]},\"finishReason\":\"STOP\"}]}");
    EXPECT(capture.done == 0);
    gemini_events_finalize(&parser);
    EXPECT(capture.done == 1);
    EXPECT(capture.errors == 0);
    EXPECT(capture.turn.n_items == 4);
    if (capture.turn.n_items == 4) {
        const struct item *items = capture.turn.items;
        EXPECT(items[0].kind == ITEM_REASONING);
        EXPECT_STR_EQ(items[0].reasoning_text, "Thinking");
        EXPECT(items[1].kind == ITEM_ASSISTANT_MESSAGE);
        EXPECT_STR_EQ(items[1].text, "Reading");
        EXPECT(items[2].kind == ITEM_REASONING);
        EXPECT(items[3].kind == ITEM_TOOL_CALL);
        EXPECT_STR_EQ(items[3].tool_name, "read");
        EXPECT_STR_EQ(items[3].tool_arguments_json, "{\"path\":\"a\"}");
        json_t *replay = json_loads(items[2].reasoning_json, 0, NULL);
        EXPECT_STR_EQ(json_string_value(json_object_get(replay, "wireId")), "wire-id");
        EXPECT_STR_EQ(json_string_value(json_object_get(replay, "geminiCall")), items[3].call_id);
        EXPECT_STR_EQ(json_string_value(json_object_get(replay, "thoughtSignature")), "callsig");
        json_decref(replay);
    }
    gemini_events_free(&parser);
    turn_reset(&capture.turn);
}

static void expect_terminal_error(const char *data, enum api_error_kind kind)
{
    struct gemini_events parser;
    struct capture capture = {0};
    turn_init(&capture.turn);
    gemini_events_init(&parser, capture_event, &capture);
    gemini_events_feed(&parser, data);
    gemini_events_finalize(&parser);
    EXPECT(capture.done == 0);
    EXPECT(capture.errors == 1);
    EXPECT(capture.error_kind == kind);
    gemini_events_free(&parser);
    turn_reset(&capture.turn);
}

int main(void)
{
    test_streamed_tool_call();
    expect_terminal_error("{\"candidates\":[{\"finishReason\":\"MAX_TOKENS\"}]}",
                          API_ERROR_LENGTH_LIMIT);
    expect_terminal_error("{\"promptFeedback\":{\"blockReason\":\"SAFETY\"}}", API_ERROR_OTHER);
    expect_terminal_error("{\"error\":{\"message\":\"request rejected\"}}", API_ERROR_OTHER);
    expect_terminal_error("{\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"partial\"}]}}]}",
                          API_ERROR_OTHER);
    T_REPORT();
}
