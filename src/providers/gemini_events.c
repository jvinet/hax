/* SPDX-License-Identifier: MIT */
#include "providers/gemini_events.h"

#include <jansson.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "provider.h"
#include "xalloc.h"
#include "system/rand.h"

void gemini_events_init(struct gemini_events *parser, stream_cb callback, void *callback_user)
{
    *parser = (struct gemini_events){
        .callback = callback,
        .callback_user = callback_user,
        .usage = {-1, -1, -1, -1, -1, -1},
        .candidate_tokens = -1,
        .thought_tokens = -1,
    };
}

void gemini_events_free(struct gemini_events *parser)
{
    free(parser->finish_reason);
    free(parser->response_id);
    free(parser->served_model);
}

static void emit(struct gemini_events *parser, struct stream_event event)
{
    parser->callback(&event, parser->callback_user);
}

static struct stream_response response_of(const struct gemini_events *parser)
{
    return (struct stream_response){.id = parser->response_id, .model = parser->served_model};
}

static void emit_error(struct gemini_events *parser, const char *message, const char *code,
                       const char *detail)
{
    parser->terminal_error = 1;
    struct stream_response response = response_of(parser);
    emit(parser, (struct stream_event){.kind = EV_ERROR,
                                       .u.error = {.message = message,
                                                   .code = code,
                                                   .detail = detail,
                                                   .usage = &parser->usage,
                                                   .response = &response}});
}

static void emit_replay_state(struct gemini_events *parser, json_t *state)
{
    char *json = json_dumps(state, JSON_COMPACT);
    json_decref(state);
    if (json) {
        emit(parser,
             (struct stream_event){.kind = EV_REASONING_ITEM, .u.reasoning_item = {.json = json}});
        free(json);
    }
}

static void emit_call(struct gemini_events *parser, json_t *call, const char *signature)
{
    const char *name = json_string_value(json_object_get(call, "name"));
    if (!name || !*name) {
        emit_error(parser, "Gemini returned a function call without a name", NULL, NULL);
        return;
    }
    char id[37];
    gen_uuid_v4(id);
    const char *wire_id = json_string_value(json_object_get(call, "id"));
    if (wire_id || signature) {
        json_t *state = json_pack("{s:s}", "geminiCall", id);
        if (wire_id)
            json_object_set_new(state, "wireId", json_string(wire_id));
        if (signature)
            json_object_set_new(state, "thoughtSignature", json_string(signature));
        emit_replay_state(parser, state);
    }

    json_t *args = json_object_get(call, "args");
    char *serialized = json_is_object(args) ? json_dumps(args, JSON_COMPACT) : NULL;
    emit(parser, (struct stream_event){.kind = EV_TOOL_CALL_START,
                                       .u.tool_call_start = {.id = id, .name = name}});
    emit(parser,
         (struct stream_event){
             .kind = EV_TOOL_CALL_DELTA,
             .u.tool_call_delta = {.id = id, .args_delta = serialized ? serialized : "{}"}});
    emit(parser, (struct stream_event){.kind = EV_TOOL_CALL_END, .u.tool_call_end = {.id = id}});
    free(serialized);
    parser->has_calls = 1;
}

static void feed_part(struct gemini_events *parser, json_t *part)
{
    const char *signature = json_string_value(json_object_get(part, "thoughtSignature"));
    if (signature && !*signature)
        signature = NULL;
    json_t *call = json_object_get(part, "functionCall");
    if (json_is_object(call)) {
        emit_call(parser, call, signature);
        return;
    }

    const char *text = json_string_value(json_object_get(part, "text"));
    int thought = json_is_true(json_object_get(part, "thought"));
    if (thought)
        emit(parser, (struct stream_event){.kind = EV_REASONING_DELTA,
                                           .u.reasoning_delta = {.text = text}});
    else if (text && *text)
        emit(parser, (struct stream_event){.kind = EV_TEXT_DELTA, .u.text_delta = {.text = text}});
    if (signature) {
        json_t *replay =
            json_pack("{s:s,s:s}", "text", text ? text : "", "thoughtSignature", signature);
        if (thought)
            json_object_set_new(replay, "thought", json_true());
        emit_replay_state(parser, json_pack("{s:o}", "geminiPart", replay));
    }
}

static void capture_count(const json_t *usage, const char *member, long *out)
{
    const json_t *value = json_object_get(usage, member);
    if (json_is_integer(value) && json_integer_value(value) >= 0 &&
        json_integer_value(value) <= LONG_MAX)
        *out = (long)json_integer_value(value);
}

static void capture_usage(struct gemini_events *parser, const json_t *usage)
{
    capture_count(usage, "promptTokenCount", &parser->usage.input_tokens);
    capture_count(usage, "cachedContentTokenCount", &parser->usage.cached_tokens);
    capture_count(usage, "candidatesTokenCount", &parser->candidate_tokens);
    capture_count(usage, "thoughtsTokenCount", &parser->thought_tokens);
    if (parser->candidate_tokens >= 0 || parser->thought_tokens >= 0) {
        long candidates = parser->candidate_tokens > 0 ? parser->candidate_tokens : 0;
        long thoughts = parser->thought_tokens > 0 ? parser->thought_tokens : 0;
        parser->usage.output_tokens =
            thoughts > LONG_MAX - candidates ? LONG_MAX : candidates + thoughts;
    }
    const json_t *cost = json_object_get(usage, "cost");
    if (json_is_number(cost) && json_number_value(cost) >= 0)
        parser->usage.cost = json_number_value(cost);
}

static void capture_identity(char **field, const json_t *root, const char *key)
{
    const char *value = json_string_value(json_object_get(root, key));
    if (value && *value && !*field)
        *field = xstrdup(value);
}

void gemini_events_feed(struct gemini_events *parser, const char *data)
{
    if (parser->terminal_error || !data)
        return;
    json_t *root = json_loads(data, 0, NULL);
    if (!root)
        return;
    capture_identity(&parser->response_id, root, "responseId");
    capture_identity(&parser->served_model, root, "modelVersion");
    capture_usage(parser, json_object_get(root, "usageMetadata"));

    json_t *error = json_object_get(root, "error");
    if (json_is_object(error)) {
        const char *message = json_string_value(json_object_get(error, "message"));
        emit_error(parser, message ? message : "Gemini provider error",
                   json_string_value(json_object_get(error, "status")), message);
        goto out;
    }
    json_t *feedback = json_object_get(root, "promptFeedback");
    const char *blocked = json_string_value(json_object_get(feedback, "blockReason"));
    if (blocked && strcmp(blocked, "BLOCK_REASON_UNSPECIFIED") != 0) {
        char *message = xasprintf("Gemini blocked the prompt: %s", blocked);
        emit_error(parser, message, blocked,
                   json_string_value(json_object_get(feedback, "blockReasonMessage")));
        free(message);
        goto out;
    }
    json_t *candidate = json_array_get(json_object_get(root, "candidates"), 0);
    json_t *parts = json_object_get(json_object_get(candidate, "content"), "parts");
    size_t i;
    json_t *part;
    json_array_foreach(parts, i, part)
    {
        feed_part(parser, part);
        if (parser->terminal_error)
            goto out;
    }
    const char *reason = json_string_value(json_object_get(candidate, "finishReason"));
    if (reason && *reason && strcmp(reason, "FINISH_REASON_UNSPECIFIED") != 0 &&
        !parser->finish_reason)
        parser->finish_reason = xstrdup(reason);
out:
    json_decref(root);
}

void gemini_events_finalize(struct gemini_events *parser)
{
    if (parser->terminal_error)
        return;
    const char *reason = parser->finish_reason;
    if (!reason) {
        emit_error(parser, "stream ended before completion", NULL, NULL);
    } else if (strcmp(reason, "STOP") == 0) {
        emit(parser, (struct stream_event){
                         .kind = EV_DONE,
                         .u.done = {.stop_reason = parser->has_calls ? "tool_calls" : "stop",
                                    .usage = parser->usage,
                                    .response = response_of(parser)}});
    } else {
        char *message = xasprintf("response incomplete: %s", reason);
        emit_error(parser, message, reason, NULL);
        free(message);
    }
}
