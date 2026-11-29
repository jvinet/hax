/* SPDX-License-Identifier: MIT */
#include "providers/gemini_body.h"

#include <jansson.h>
#include <stdlib.h>
#include <string.h>

#include "provider.h"
#include "tool_schema.h"
#include "xalloc.h"
#include "providers/wire.h"
#include "text/url.h"

char *gemini_endpoint(const char *base_url, const char *model)
{
    char *encoded = url_encode(model);
    char *endpoint = xasprintf("%s/models/%s:streamGenerateContent?alt=sse", base_url, encoded);
    free(encoded);
    return endpoint;
}

static json_t *text_part(const char *text)
{
    return json_pack("{s:s}", "text", text ? text : "");
}

static json_t *replay_state(const struct item *item, const char *provider, const char *model)
{
    if (item->kind != ITEM_REASONING || !item->reasoning_json ||
        !provider_provenance_matches(item, provider, model))
        return NULL;
    return json_loads(item->reasoning_json, 0, NULL);
}

static json_t *call_state(const struct item *items, size_t index, const char *provider,
                          const char *model)
{
    json_t *state = index ? replay_state(&items[index - 1], provider, model) : NULL;
    const char *id = json_string_value(json_object_get(state, "geminiCall"));
    if (id && items[index].call_id && strcmp(id, items[index].call_id) == 0)
        return state;
    json_decref(state);
    return NULL;
}

static json_t *tool_call_part(const struct item *item, json_t *state, int first_call)
{
    json_t *args =
        item->tool_arguments_json ? json_loads(item->tool_arguments_json, 0, NULL) : NULL;
    if (!json_is_object(args)) {
        json_decref(args);
        args = json_object();
    }
    json_t *call = json_pack("{s:s,s:o}", "name", item->tool_name, "args", args);
    json_t *part = json_pack("{s:o}", "functionCall", call);
    json_t *wire_id = json_object_get(state, "wireId");
    if (wire_id)
        json_object_set(call, "id", wire_id);
    json_t *signature = json_object_get(state, "thoughtSignature");
    if (signature)
        json_object_set(part, "thoughtSignature", signature);
    else if (first_call)
        /* Gemini requires a signature on the first call; this marker accepts unsigned history. */
        json_object_set_new(part, "thoughtSignature",
                            json_string("skip_thought_signature_validator"));
    return part;
}

static json_t *tool_result_part(const struct context *context, size_t index, const char *provider,
                                const char *model)
{
    const struct item *items = context->items;
    const struct item *result = &items[index];
    const struct item *call = NULL;
    for (size_t i = index; i > 0; i--) {
        const struct item *candidate = &items[i - 1];
        if (candidate->kind == ITEM_TOOL_CALL && candidate->call_id && result->call_id &&
            strcmp(candidate->call_id, result->call_id) == 0) {
            call = candidate;
            break;
        }
    }
    if (!call || !call->tool_name)
        return NULL;

    json_t *response = json_pack("{s:s,s:{s:s}}", "name", call->tool_name, "response", "output",
                                 result->output ? result->output : "");
    json_t *state = call_state(items, (size_t)(call - items), provider, model);
    json_t *wire_id = json_object_get(state, "wireId");
    if (wire_id)
        json_object_set(response, "id", wire_id);
    json_decref(state);

    json_t *media = json_array();
    for (size_t i = 0; i < result->n_images; i++) {
        const struct item_image *image = &result->images[i];
        if (context->image_input != 0) {
            json_array_append_new(media, json_pack("{s:{s:s,s:s}}", "inlineData", "mimeType",
                                                   image->mime, "data", image->data_b64));
        } else {
            char *placeholder = item_image_placeholder(image);
            json_t *output = json_object_get(response, "response");
            char *text = xasprintf("%s\n%s", json_string_value(json_object_get(output, "output")),
                                   placeholder);
            json_object_set_new(output, "output", json_string(text));
            free(text);
            free(placeholder);
        }
    }
    if (json_array_size(media) > 0)
        json_object_set_new(response, "parts", media);
    else
        json_decref(media);
    return json_pack("{s:o}", "functionResponse", response);
}

/* Visible text already entered the conversation as deltas. Restore the signed part's original
 * boundary without including the same text twice. */
static void restore_signed_text(json_t *parts, json_t *part)
{
    const char *text = json_string_value(json_object_get(part, "text"));
    if (!text || !*text || json_is_true(json_object_get(part, "thought")))
        return;
    size_t count = json_array_size(parts);
    json_t *last = count ? json_array_get(parts, count - 1) : NULL;
    const char *combined = json_string_value(json_object_get(last, "text"));
    if (!combined || json_object_get(last, "thoughtSignature"))
        return;
    size_t total = strlen(combined);
    size_t signed_size = strlen(text);
    if (total < signed_size || strcmp(combined + total - signed_size, text) != 0)
        return;
    if (total == signed_size)
        json_array_remove(parts, count - 1);
    else
        json_object_set_new(last, "text", json_stringn(combined, total - signed_size));
}

enum content_role { ROLE_NONE, ROLE_USER, ROLE_MODEL, ROLE_TOOL };

static json_t *build_contents(const struct context *context, const char *provider,
                              const char *model)
{
    json_t *contents = json_array();
    json_t *parts = NULL;
    enum content_role current = ROLE_NONE;
    int first_call = 1;
    for (size_t i = 0; i < context->n_items; i++) {
        const struct item *item = &context->items[i];
        enum content_role role = ROLE_MODEL;
        json_t *part = NULL;
        switch (item->kind) {
        case ITEM_USER_MESSAGE:
            role = ROLE_USER;
            part = text_part(item->text);
            break;
        case ITEM_ASSISTANT_MESSAGE:
            if (item->text && *item->text)
                part = text_part(item->text);
            break;
        case ITEM_REASONING: {
            json_t *state = replay_state(item, provider, model);
            part = json_incref(json_object_get(state, "geminiPart"));
            json_decref(state);
            if (part && current == ROLE_MODEL)
                restore_signed_text(parts, part);
            break;
        }
        case ITEM_TOOL_CALL: {
            json_t *state = call_state(context->items, i, provider, model);
            part = tool_call_part(item, state, current != ROLE_MODEL || first_call);
            json_decref(state);
            break;
        }
        case ITEM_TOOL_RESULT:
            role = ROLE_TOOL;
            part = tool_result_part(context, i, provider, model);
            break;
        case ITEM_TURN_BOUNDARY:
            current = ROLE_NONE;
            break;
        case ITEM_TURN_USAGE:
            break;
        }
        if (!part)
            continue;
        if (role != current) {
            parts = json_array();
            json_array_append_new(contents,
                                  json_pack("{s:s,s:o}", "role",
                                            role == ROLE_MODEL ? "model" : "user", "parts", parts));
            current = role;
            first_call = 1;
        }
        json_array_append_new(parts, part);
        if (item->kind == ITEM_TOOL_CALL)
            first_call = 0;
    }
    return contents;
}

static const char *thinking_level(const char *effort)
{
    if (!effort)
        return NULL;
    static const char *const levels[][2] = {{"minimal", "MINIMAL"},
                                            {"low", "LOW"},
                                            {"medium", "MEDIUM"},
                                            {"high", "HIGH"},
                                            {"xhigh", "XHIGH"}};
    for (size_t i = 0; i < sizeof(levels) / sizeof(levels[0]); i++)
        if (strcmp(effort, levels[i][0]) == 0)
            return levels[i][1];
    return NULL;
}

json_t *gemini_build_body(const struct context *context, const char *provider_id, const char *model,
                          const struct wire_body_opts *opts)
{
    json_t *body = json_pack("{s:o}", "contents", build_contents(context, provider_id, model));
    if (context->system_prompt && *context->system_prompt)
        json_object_set_new(body, "systemInstruction",
                            json_pack("{s:[o]}", "parts", text_part(context->system_prompt)));
    if (context->n_tools > 0) {
        json_t *declarations = json_array();
        for (size_t i = 0; i < context->n_tools; i++) {
            const struct tool_def *tool = &context->tools[i];
            json_array_append_new(declarations,
                                  json_pack("{s:s,s:s,s:o}", "name", tool->name, "description",
                                            tool->description, "parametersJsonSchema",
                                            tool_schema_build(tool)));
        }
        json_object_set_new(body, "tools",
                            json_pack("[{s:o}]", "functionDeclarations", declarations));
    }
    json_t *generation = json_object();
    if (opts->max_tokens > 0)
        json_object_set_new(generation, "maxOutputTokens", json_integer(opts->max_tokens));
    const char *level = thinking_level(context->effort);
    if (level || opts->show_reasoning) {
        json_t *thinking = json_object();
        if (level)
            json_object_set_new(thinking, "thinkingLevel", json_string(level));
        if (opts->show_reasoning)
            json_object_set_new(thinking, "includeThoughts", json_true());
        json_object_set_new(generation, "thinkingConfig", thinking);
    }
    if (json_object_size(generation) > 0)
        json_object_set_new(body, "generationConfig", generation);
    else
        json_decref(generation);
    return body;
}
