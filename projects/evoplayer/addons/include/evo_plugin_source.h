/*
 * evo_plugin_source - `source` plugins as providers (#398). See
 * docs/plugins/hooks.md (source) and evo_plugin_source.c.
 */
#ifndef EVO_PLUGIN_SOURCE_H
#define EVO_PLUGIN_SOURCE_H

#include <stddef.h>

#include "evo_provider.h"

#ifdef __cplusplus
extern "C" {
#endif

/* A list()/search() result -> catalog rows (rows without id or title are
 * dropped; art must be http(s)). *has_more from {more = true}. */
int  evo_plugin_source_items(const char *json, const char *parent, evo_provider_item_t *out, int max,
                             int *has_more);
/* A resolve() result (a URL, a stream table, or a list of them) -> choices.
 * Only http(s) URLs; headers with a line break are dropped. */
int  evo_plugin_source_streams(const char *json, evo_stream_choice_t *out, int max);
/* "org.example.tv" -> "org-example-tv" (a valid provider id, under 24 chars). */
void evo_plugin_source_provider_id(const char *plugin_id, char *out, size_t cap);
/* Main thread, now and then: adds running `source` plugins to the provider
 * list and takes stopped ones off it. */
void evo_plugin_source_sync(void);

#ifdef __cplusplus
}
#endif

#endif /* EVO_PLUGIN_SOURCE_H */
