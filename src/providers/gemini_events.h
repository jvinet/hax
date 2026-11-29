/* SPDX-License-Identifier: MIT */
#ifndef HAX_PROVIDERS_GEMINI_EVENTS_H
#define HAX_PROVIDERS_GEMINI_EVENTS_H

#include "provider.h"

struct gemini_events {
    stream_cb callback;
    void *callback_user;
    struct stream_usage usage;
    long candidate_tokens;
    long thought_tokens;
    char *finish_reason;
    char *response_id;
    char *served_model;
    int terminal_error;
    int has_calls;
};

void gemini_events_init(struct gemini_events *parser, stream_cb callback, void *callback_user);
void gemini_events_feed(struct gemini_events *parser, const char *data);
void gemini_events_finalize(struct gemini_events *parser);
void gemini_events_free(struct gemini_events *parser);

#endif /* HAX_PROVIDERS_GEMINI_EVENTS_H */
