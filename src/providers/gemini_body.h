/* SPDX-License-Identifier: MIT */
#ifndef HAX_PROVIDERS_GEMINI_BODY_H
#define HAX_PROVIDERS_GEMINI_BODY_H

#include <jansson.h>

struct context;
struct wire_body_opts;

char *gemini_endpoint(const char *base_url, const char *model);
json_t *gemini_build_body(const struct context *context, const char *provider_id, const char *model,
                          const struct wire_body_opts *opts);

#endif /* HAX_PROVIDERS_GEMINI_BODY_H */
