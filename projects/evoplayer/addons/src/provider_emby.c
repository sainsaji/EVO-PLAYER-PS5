/*
 * provider_emby.c — Emby behind the evo_provider_t vtable.
 *
 * A thin vtable over the shared media-server client (addon_emby.c), which
 * provider_jellyfin.c uses too. Browsing is EVO's own screen (the
 * media-server look of the provider screen); Emby's web client in
 * the system browser (#101) stays reachable as the "web version" from the
 * provider chooser.
 */
#include "evo_provider.h"
#include "addon_emby.h"

#define C ms_client(MS_EMBY)

static int  emby_p_init(void)          { return ms_load(C); }
static void emby_p_shutdown(void)      { }
static int  emby_p_configured(void)    { return ms_is_configured(C); }
static int  emby_p_needs_sign_in(void) { return ms_needs_sign_in(C); }

static int emby_p_suggest_user(void (*cb)(const char *, void *), void *ud)
{
    return ms_suggest_user(C, cb, ud);
}

static int emby_p_sign_in(const char *u, const char *p, evo_provider_auth_cb cb, void *ud)
{
    return ms_sign_in(C, u, p, cb, ud);
}

static int emby_p_list(const char *parent, int page, evo_provider_items_cb cb, void *ud)
{
    return ms_list_catalog(C, parent, page, cb, ud);
}

static int emby_p_search(const char *q, int page, evo_provider_items_cb cb, void *ud)
{
    return ms_search(C, q, page, cb, ud);
}

static int emby_p_resolve(const char *id, evo_provider_resolve_cb cb, void *ud)
{
    return ms_resolve(C, id, cb, ud);
}

static void emby_p_progress(const char *id, int64_t pos, int64_t dur, evo_provider_play_state_t st)
{
    ms_report(C, id, pos, dur, st);
}

static int emby_p_item_action(const char *id, const char *action, evo_provider_done_cb cb, void *ud)
{
    return ms_item_action(C, id, action, cb, ud);
}

static int emby_p_segments(const char *id, evo_provider_segments_cb cb, void *ud)
{
    return ms_segments(C, id, cb, ud);
}

static int emby_p_next_item(const char *id, evo_provider_next_cb cb, void *ud)
{
    return ms_next_item(C, id, cb, ud);
}

static int emby_p_panel(const char *id, const char *kind, evo_provider_rows_cb cb, void *ud)
{
    return ms_panel(C, id, kind, cb, ud);
}

static void emby_p_chosen(const char *id, const evo_stream_choice_t *ch)
{
    ms_stream_chosen(C, id, ch);
}

static int  emby_p_signed_in(void) { return ms_is_signed_in(C); }
static void emby_p_sign_out(void)  { ms_sign_out(C); }
static const char *emby_p_get_source(void)       { return ms_get_source(C); }
static int         emby_p_set_source(const char *v) { return ms_set_source(C, v); }

const evo_provider_t evo_provider_emby = {
    .id              = "emby",
    .name            = "Emby",
    .icon            = "brand_emby.png",
    .caps            = EVO_PROVIDER_CAP_CATALOG | EVO_PROVIDER_CAP_SEARCH |
                       EVO_PROVIDER_CAP_RESOLVE | EVO_PROVIDER_CAP_PROGRESS |
                       EVO_PROVIDER_CAP_CONFIG  | EVO_PROVIDER_CAP_WEBUI |
                       EVO_PROVIDER_CAP_PICK,
    .api_version     = EVO_PROVIDER_API_VERSION,
    .init            = emby_p_init,
    .shutdown        = emby_p_shutdown,
    .is_configured   = emby_p_configured,
    .list_catalog    = emby_p_list,
    .search          = emby_p_search,
    .resolve         = emby_p_resolve,
    .report_progress = emby_p_progress,
    .stream_chosen   = emby_p_chosen,
    .item_action     = emby_p_item_action,
    .segments        = emby_p_segments,
    .next_item       = emby_p_next_item,
    .panel           = emby_p_panel,
    .get_source      = emby_p_get_source,
    .set_source      = emby_p_set_source,
    .web_ui_url      = emby_p_get_source,
    .web_ui_path     = "/web/index.html",
    .needs_sign_in   = emby_p_needs_sign_in,
    .suggest_user    = emby_p_suggest_user,
    .sign_in         = emby_p_sign_in,
    .ui_embedded     = "mediaserver",
    .is_signed_in    = emby_p_signed_in,
    .sign_out        = emby_p_sign_out,
};
