#include "evo_rmlui_bridge.h"
#include "evo_rmlui_app.h"
#include "evo_rmlui_devstate.h"
#include "evo_error.h"
#if defined(EVO_AGC_DEVICE)
#include "evo_hui.h"
#endif

extern "C" {

bool evo_rmlui_init(int screen_width, int screen_height) {
    return EvoRmlApp::Instance().Initialize(screen_width, screen_height);
}

void evo_rmlui_shutdown(void) {
#if defined(EVO_AGC_DEVICE)
    evo_hui_shutdown();
#endif
    EvoRmlApp::Instance().Shutdown();
}

bool evo_rmlui_is_initialized(void) {
    return EvoRmlApp::Instance().IsInitialized();
}

int evo_rmlui_needs_frame(void) {
    return EvoRmlApp::Instance().GlNeedsFrame() ? 1 : 0;
}

int evo_rmlui_consume_drew(void) {
    return EvoRmlApp::Instance().GlConsumeDrew() ? 1 : 0;
}

void evo_rmlui_set_active(int active) {
    EvoRmlApp::Instance().GlSetActive(active != 0);
}

void evo_rmlui_end_frame(void) {
#if defined(EVO_AGC_DEVICE)
    evo_hui_end_frame();
#endif
    EvoRmlApp::Instance().GlEndFrame();
}

int evo_rmlui_blit_mode(void) {
    return EvoRmlApp::Instance().GlBlitMode() ? 1 : 0;
}

void evo_rmlui_update_changelog(const evo_rmlui_changelog_params_t* p) {
    if (!p) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_update_changelog(p);
#endif
    EvoChangelogState state;
    state.title = p->title ? p->title : "CHANGELOG";
    state.subtitle = p->subtitle ? p->subtitle : "";
    state.rail_focused = (p->rail_focused != 0);
    state.release_total = p->release_total;
    state.cursor_index = p->cursor_index;

    for (int i = 0; i < p->release_count && i < EVO_RMLUI_CL_RELEASES; i++) {
        EvoChangelogRelease r;
        r.version = p->releases[i].version ? p->releases[i].version : "";
        r.tagline = p->releases[i].tagline ? p->releases[i].tagline : "";
        r.date = p->releases[i].date ? p->releases[i].date : "";
        r.is_focused = (p->releases[i].is_focused != 0);
        state.releases.push_back(r);
    }

    state.detail_version = p->detail_version ? p->detail_version : "";
    state.detail_tagline = p->detail_tagline ? p->detail_tagline : "";
    state.item_total = p->item_total;

    for (int i = 0; i < p->item_count && i < EVO_RMLUI_CL_ITEMS; i++) {
        state.items.emplace_back(
            p->items[i].kind ? p->items[i].kind : "",
            p->items[i].text ? p->items[i].text : "");
    }

    EvoRmlApp::Instance().UpdateChangelogState(state);
}

void evo_rmlui_render_changelog(uint32_t* framebuffer, int width, int height) {
#if defined(EVO_AGC_DEVICE)
    if (EvoRmlApp::Instance().GlActive() && evo_hui_render_changelog(width, height)) {
        EvoRmlApp::Instance().NoteExternalDraw();
        return;
    }
#endif
    EvoRmlApp::Instance().RenderChangelog(framebuffer, width, height);
}

void evo_rmlui_update_reader(const evo_rmlui_reader_params_t* p) {
    if (!p) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_update_reader(p);
#endif
    EvoReaderState state;
    state.title = p->title ? p->title : "";
    state.subtitle = p->subtitle ? p->subtitle : "";
    state.badge = p->badge ? p->badge : "";
    state.rail_focused = (p->rail_focused != 0);
    state.face = p->face;
    state.progress = p->progress;
    state.visible_frac = p->visible_frac;
    state.notice = p->notice ? p->notice : "";
    state.footnote = p->footnote ? p->footnote : "";

    for (int i = 0; i < p->line_count && i < EVO_RMLUI_READER_LINES; i++) {
        state.lines.push_back(p->lines[i] ? p->lines[i] : "");
    }

    EvoRmlApp::Instance().UpdateReaderState(state);
}

void evo_rmlui_render_reader(uint32_t* framebuffer, int width, int height) {
#if defined(EVO_AGC_DEVICE)
    if (EvoRmlApp::Instance().GlActive() && evo_hui_render_reader(width, height)) {
        EvoRmlApp::Instance().NoteExternalDraw();
        return;
    }
#endif
    EvoRmlApp::Instance().RenderReader(framebuffer, width, height);
}

void evo_rmlui_update_image(const evo_rmlui_image_params_t* p) {
    if (!p) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_update_image(p);
#endif
    EvoImageState s;
    s.title  = p->title ? p->title : "";
    s.loaded = (p->loaded != 0 && p->pixels && p->w > 0 && p->h > 0);
    s.pixels = s.loaded ? p->pixels : nullptr;
    s.w = s.loaded ? p->w : 0;
    s.h = s.loaded ? p->h : 0;
    if (s.loaded) {
        char b[48];
        std::snprintf(b, sizeof b, "%d x %d", p->w, p->h);
        s.dims = b;
    } else {
        s.dims = "IMAGE FILE";
    }
    EvoRmlApp::Instance().UpdateImageState(s);
}

void evo_rmlui_render_image(uint32_t* framebuffer, int width, int height) {
#if defined(EVO_AGC_DEVICE)
    if (EvoRmlApp::Instance().GlActive() && evo_hui_render_image(width, height)) {
        EvoRmlApp::Instance().NoteExternalDraw();
        return;
    }
#endif
    EvoRmlApp::Instance().RenderImage(framebuffer, width, height);
}

void evo_rmlui_update_surround(const evo_rmlui_surround_params_t* p) {
#if defined(EVO_AGC_DEVICE)
    if (p) evo_hui_update_surround(p);
#endif
    if (!p) return;
    EvoSurroundState state;
    std::memcpy(&state.p, p, sizeof(state.p));
    state.p.cal_message = nullptr;
    state.cal_message = p->cal_message ? p->cal_message : "";
    for (int i = 0; i < EVO_RMLUI_SURROUND_SPEAKERS; i++) {
        state.p.speakers[i].name = nullptr;
        state.p.speakers[i].label = nullptr;
        if (i >= p->speaker_count) continue;
        state.names[i] = p->speakers[i].name ? p->speakers[i].name : "";
        state.labels[i] = p->speakers[i].label ? p->speakers[i].label : "";
    }
    EvoRmlApp::Instance().UpdateSurroundState(state);
}

void evo_rmlui_render_surround(uint32_t* framebuffer, int width, int height) {
#if defined(EVO_AGC_DEVICE)
    if (EvoRmlApp::Instance().GlActive() && evo_hui_render_surround(width, height)) {
        EvoRmlApp::Instance().NoteExternalDraw();
        return;
    }
#endif
    EvoRmlApp::Instance().RenderSurround(framebuffer, width, height);
}

void evo_rmlui_update_browser(const evo_rmlui_browser_params_t* p) {
    if (!p) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_update_browser(p);
#endif
    EvoBrowserState state;
    state.path = p->path ? p->path : "";
    state.title = p->title ? p->title : "";
    state.at_root = (p->at_root != 0);
    state.rail_focused = (p->rail_focused != 0);
    state.sidebar_focused = (p->sidebar_focused != 0);
    state.sidebar_index = p->sidebar_index;
    state.active_source = p->active_source;
    state.filter_focused = (p->filter_focused != 0);
    state.filter_selected = p->filter_selected;
    state.filter_labels.clear();
    for (int i = 0; i < p->filter_count && i < 4; i++)
        state.filter_labels.push_back(p->filter_labels[i] ? p->filter_labels[i] : "");
    state.total_count = p->total_count;
    state.cursor_index = p->cursor_index;

    for (int i = 0; i < p->row_count && i < EVO_RMLUI_BROWSER_ROWS; i++) {
        EvoBrowserRow r;
        r.name = p->rows[i].name ? p->rows[i].name : "";
        r.detail = p->rows[i].detail ? p->rows[i].detail : "";
        r.icon_path = p->rows[i].icon_path ? p->rows[i].icon_path : "";
        r.badge = p->rows[i].badge ? p->rows[i].badge : "";
        r.duration = p->rows[i].duration ? p->rows[i].duration : "";
        r.progress = p->rows[i].progress;
        r.is_favorite = (p->rows[i].is_favorite != 0);
        r.is_focused = (p->rows[i].is_focused != 0);
        r.art = p->rows[i].art;
        r.art_w = p->rows[i].art_w;
        r.art_h = p->rows[i].art_h;
        state.rows.push_back(r);
    }

    state.is_empty = (p->is_empty != 0);
    state.empty_title = p->empty_title ? p->empty_title : "";
    state.empty_hint = p->empty_hint ? p->empty_hint : "";
    state.loading = (p->loading != 0);
    state.loading_text = p->loading_text ? p->loading_text : "";
    state.failed = (p->failed != 0);

    state.ins_name = p->ins_name ? p->ins_name : "";
    state.ins_kind = p->ins_kind ? p->ins_kind : "";
    state.ins_ext = p->ins_ext ? p->ins_ext : "";
    state.ins_probing = (p->ins_probing != 0);
    state.ins_preview_badge = p->ins_preview_badge ? p->ins_preview_badge : "";
    state.ins_preview = p->ins_preview;
    state.ins_preview_w = p->ins_preview_w;
    state.ins_preview_h = p->ins_preview_h;

    for (int i = 0; i < p->ins_prop_count && i < EVO_RMLUI_BROWSER_PROPS; i++) {
        state.ins_props.emplace_back(
            p->ins_props[i].key ? p->ins_props[i].key : "",
            p->ins_props[i].value ? p->ins_props[i].value : "");
    }

    state.status_res = p->status_res ? p->status_res : "";
    state.status_vcodec = p->status_vcodec ? p->status_vcodec : "";
    state.status_acodec = p->status_acodec ? p->status_acodec : "";
    state.status_duration = p->status_duration ? p->status_duration : "";
    state.status_size = p->status_size ? p->status_size : "";

    state.action_menu_open = (p->action_menu_open != 0);
    state.action_menu_focused = p->action_menu_focused;
    state.action_menu_target = p->action_menu_target ? p->action_menu_target : "";
    state.action_paste_enabled = (p->action_paste_enabled != 0);
    state.action_target_sub = p->action_target_sub ? p->action_target_sub : "";
    state.action_clipboard_info = p->action_clipboard_info ? p->action_clipboard_info : "";
    state.action_menu_count = p->action_menu_count;
    state.action_menu_eyebrow = p->action_menu_eyebrow ? p->action_menu_eyebrow : "";
    state.action_menu_items.clear();
    for (int i = 0; i < p->action_menu_count && i < 7; ++i) {
        EvoBrowserState::ActionMenuItem it;
        it.label = p->action_menu_items[i].label ? p->action_menu_items[i].label : "";
        it.desc = p->action_menu_items[i].desc ? p->action_menu_items[i].desc : "";
        it.icon_path = p->action_menu_items[i].icon_path ? p->action_menu_items[i].icon_path : "";
        it.danger = (p->action_menu_items[i].danger != 0);
        state.action_menu_items.push_back(it);
    }
    state.footer_triangle_label = p->footer_triangle_label ? p->footer_triangle_label : "";
    state.footer_options_label = p->footer_options_label ? p->footer_options_label : "";

    state.transfer_modal_open = (p->transfer_modal_open != 0);
    state.transfer_op_title = p->transfer_op_title ? p->transfer_op_title : "";
    state.transfer_item_name = p->transfer_item_name ? p->transfer_item_name : "";
    state.transfer_speed_str = p->transfer_speed_str ? p->transfer_speed_str : "";
    state.transfer_bytes_str = p->transfer_bytes_str ? p->transfer_bytes_str : "";
    state.transfer_eta_str = p->transfer_eta_str ? p->transfer_eta_str : "";
    state.transfer_percent_str = p->transfer_percent_str ? p->transfer_percent_str : "";
    state.transfer_progress_pct = p->transfer_progress_pct;
    state.transfer_src_path = p->transfer_src_path ? p->transfer_src_path : "";
    state.transfer_dst_path = p->transfer_dst_path ? p->transfer_dst_path : "";

    EvoRmlApp::Instance().UpdateBrowserState(state);
}

void evo_rmlui_render_browser(uint32_t* framebuffer, int width, int height) {
#if defined(EVO_AGC_DEVICE)
    if (EvoRmlApp::Instance().GlActive() && evo_hui_render_browser(width, height)) {
        EvoRmlApp::Instance().NoteExternalDraw();
        return;
    }
#endif
    EvoRmlApp::Instance().RenderBrowser(framebuffer, width, height);
}

void evo_rmlui_set_version(const char* version) {
    EvoRmlApp::Instance().SetVersion(version ? version : "");
}

void evo_rmlui_update_list(const evo_rmlui_list_params_t* p) {
    if (!p) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_update_list(p);
#endif
    EvoListState state;
    state.title = p->title ? p->title : "";
    state.subtitle = p->subtitle ? p->subtitle : "";
    state.section = p->section;
    state.rail_focused = (p->rail_focused != 0);
    state.total_count = p->total_count;
    state.cursor_index = p->cursor_index;

    for (int i = 0; i < p->row_count && i < EVO_RMLUI_LIST_ROWS; i++) {
        EvoListRow r;
        char cleanTitle[256];
        char cleanDetail[512];
        r.title = p->rows[i].title ? evo_url_sanitize(p->rows[i].title, cleanTitle, sizeof(cleanTitle)) : "";
        r.detail = p->rows[i].detail ? evo_url_sanitize(p->rows[i].detail, cleanDetail, sizeof(cleanDetail)) : "";
        r.icon_path = p->rows[i].icon_path ? p->rows[i].icon_path : "";
        r.badge = p->rows[i].badge ? p->rows[i].badge : "";
        r.progress = p->rows[i].progress;
        r.has_chevron = (p->rows[i].has_chevron != 0);
        r.is_focused = (p->rows[i].is_focused != 0);
        state.rows.push_back(r);
    }

    state.is_empty = (p->is_empty != 0);
    state.empty_title = p->empty_title ? p->empty_title : "";
    state.empty_hint = p->empty_hint ? p->empty_hint : "";
    state.empty_icon = p->empty_icon ? p->empty_icon : "";

    for (int i = 0; i < p->hint_count && i < 4; i++) {
        EvoListHint h;
        h.glyph_path = p->hints[i].glyph_path ? p->hints[i].glyph_path : "";
        h.label = p->hints[i].label ? p->hints[i].label : "";
        state.hints.push_back(h);
    }

    for (int i = 0; i < p->menu_count && i < EVO_RMLUI_LIST_MENU_ROWS; i++) {
        EvoListMenuRow m;
        m.label = p->menu[i].label ? p->menu[i].label : "";
        m.desc = p->menu[i].desc ? p->menu[i].desc : "";
        m.icon_path = p->menu[i].icon_path ? p->menu[i].icon_path : "";
        m.danger = (p->menu[i].danger != 0);
        state.menu.push_back(m);
    }
    state.menu_focus = p->menu_focus;
    state.menu_eyebrow = p->menu_eyebrow ? p->menu_eyebrow : "";
    state.menu_title = p->menu_title ? p->menu_title : "";
    state.menu_sub = p->menu_sub ? p->menu_sub : "";
    state.menu_icon = p->menu_icon ? p->menu_icon : "";

    EvoRmlApp::Instance().UpdateListState(state);
}

void evo_rmlui_render_list(uint32_t* framebuffer, int width, int height) {
#if defined(EVO_AGC_DEVICE)
    if (EvoRmlApp::Instance().GlActive() && evo_hui_render_list(width, height)) {
        EvoRmlApp::Instance().NoteExternalDraw();
        return;
    }
#endif
    EvoRmlApp::Instance().RenderList(framebuffer, width, height);
}

static EvoLaunchTile evo_rmlui_tile_from(const evo_rmlui_launch_tile_t& in) {
    EvoLaunchTile t;
    char cleanTitle[256];
    char cleanDetail[512];
    t.title = in.title ? evo_url_sanitize(in.title, cleanTitle, sizeof(cleanTitle)) : "";
    t.detail = in.detail ? evo_url_sanitize(in.detail, cleanDetail, sizeof(cleanDetail)) : "";
    t.icon_path = in.icon_path ? in.icon_path : "";
    t.progress = in.progress;
    t.art = in.art;
    t.art_w = in.art_w;
    t.art_h = in.art_h;
    t.is_focused = (in.is_focused != 0);
    return t;
}

void evo_rmlui_update_launch(const evo_rmlui_launch_params_t* p) {
    if (!p) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_update_launch(p);
#endif
    EvoLaunchState state;
    state.app_name = p->app_name ? p->app_name : "EVO PLAYER";
    state.version = p->version ? p->version : "";
    state.clock = p->clock ? p->clock : "";
    state.theme_name = p->theme_name ? p->theme_name : "";

    char cleanHeroTitle[256];
    char cleanHeroDetail[512];
    state.hero_eyebrow = p->hero_eyebrow ? p->hero_eyebrow : "";
    state.hero_title = p->hero_title ? evo_url_sanitize(p->hero_title, cleanHeroTitle, sizeof(cleanHeroTitle)) : "";
    state.hero_detail = p->hero_detail ? evo_url_sanitize(p->hero_detail, cleanHeroDetail, sizeof(cleanHeroDetail)) : "";
    state.hero_action = p->hero_action ? p->hero_action : "";
    state.hero_progress = p->hero_progress;
    state.hero_art = p->hero_art;
    state.hero_art_w = p->hero_art_w;
    state.hero_art_h = p->hero_art_h;
    state.hero_focused = (p->hero_focused != 0);
    state.hero_hidden = (p->hero_hidden != 0);

    state.recent_total = p->recent_total;
    state.recent_cursor = p->recent_cursor;
    for (int i = 0; i < p->recent_visible && i < EVO_RMLUI_TILES; i++)
        state.recent.push_back(evo_rmlui_tile_from(p->recent[i]));

    for (int i = 0; i < p->library_visible && i < EVO_RMLUI_TILES; i++)
        state.library.push_back(evo_rmlui_tile_from(p->library[i]));

    EvoRmlApp::Instance().UpdateLaunchState(state);
}

void evo_rmlui_render_launch(uint32_t* framebuffer, int width, int height) {
#if defined(EVO_AGC_DEVICE)
    /* ps5-homebrew-ui home screen first; RmlUi's launch.rml if the kit is off. */
    if (EvoRmlApp::Instance().GlActive() && evo_hui_render_launch(width, height)) {
        EvoRmlApp::Instance().NoteExternalDraw();
        return;
    }
#endif
    EvoRmlApp::Instance().RenderLaunch(framebuffer, width, height);
}

void evo_rmlui_update_playback_params(const evo_playback_osd_params_t* p) {
    if (!p) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_update_playback(p);
#endif
    EvoPlaybackState state;
    state.title = p->title ? p->title : "";
    state.meta = p->metadata ? p->metadata : "";
    state.res_badge = p->res_badge ? p->res_badge : "";
    state.hdr_badge = p->hdr_badge ? p->hdr_badge : "";
    state.codec_badge = p->codec_badge ? p->codec_badge : "";
    state.fps_badge = p->fps_badge ? p->fps_badge : "";
    state.audio_badge = p->audio_badge ? p->audio_badge : "";
    state.decoder_badge = p->decoder_badge ? p->decoder_badge : "";
    state.upscale_badge = p->upscale_badge ? p->upscale_badge : "";
    state.upscale_active = (p->upscale_active != 0);
    state.smooth_badge = p->smooth_badge ? p->smooth_badge : "";
    state.smooth_active = (p->smooth_active != 0);
    state.position_sec = p->position_sec;
    state.duration_sec = p->duration_sec;
    state.percentage = p->percentage;
    state.paused = (p->paused != 0);
    state.scrub_active = (p->scrub_active != 0);
    state.loading = (p->loading != 0);
    state.scrub_target = p->scrub_target;
    state.audio_track = p->audio_track ? p->audio_track : "";
    state.sub_track = p->sub_track ? p->sub_track : "";
    state.sub_delay_ms = p->sub_delay_ms;
    state.chapter_count = p->chapter_count;
    state.is_live = (p->is_live != 0);
    state.view_mode = p->view_mode;
    state.show_stats = (p->show_stats != 0);
    state.alpha = p->alpha;
    state.subtitle_text = p->subtitle_text ? p->subtitle_text : "";
    state.subtitle_face = p->subtitle_face;
    state.subtitle_raised = (p->subtitle_raised != 0);
    state.subtitle2_text = p->subtitle_text2 ? p->subtitle_text2 : "";
    state.subtitle2_position = p->subtitle2_position;
    state.subtitle2_color = p->subtitle2_color;
    state.subtitle2_face = p->subtitle2_face;
    state.subtitle2_background = p->subtitle2_background;
    state.subtitle_style = p->subtitle_style;
    state.chrome_hidden = (p->chrome_hidden != 0);
    state.fps = p->fps;
    state.debug_overlay = (p->debug_overlay != 0);
    state.music_mode = (p->music_mode != 0);
    state.music_codec = p->music_codec ? p->music_codec : "";

    EvoRmlApp::Instance().UpdatePlaybackState(state);
#if defined(EVO_USB_REMOTE) && defined(EVO_APP_MODULE)
    evo_rmlui_dev_note_osd(!state.chrome_hidden && state.alpha > 0,
                           state.show_stats, state.scrub_active);   /* #115 */
#endif
}

void evo_rmlui_update_perf_hud(const evo_perf_hud_t* p) {
#if defined(EVO_AGC_DEVICE)
    if (p) evo_hui_update_perf_hud(p);
#endif
    if (p) EvoRmlApp::Instance().UpdatePerfHud(p);
}

void evo_rmlui_update_keyboard(const evo_keyboard_params_t* p) {
#if defined(EVO_AGC_DEVICE)
    if (p) evo_hui_update_keyboard(p);
#endif
    if (p) EvoRmlApp::Instance().UpdateKeyboard(p);
}

void evo_rmlui_render_keyboard(uint32_t* framebuffer, int width, int height) {
#if defined(EVO_AGC_DEVICE)
    if (EvoRmlApp::Instance().GlActive() && evo_hui_render_keyboard(width, height)) {
        EvoRmlApp::Instance().NoteExternalKeyboard();
        return;
    }
#endif
    EvoRmlApp::Instance().RenderKeyboard(framebuffer, width, height);
}

int evo_rmlui_render_webframe(int width, int height) {
#if defined(EVO_AGC_DEVICE)
    if (EvoRmlApp::Instance().GlActive() && evo_hui_render_webframe(width, height)) {
        EvoRmlApp::Instance().NoteExternalDraw();
        return 1;
    }
#endif
    (void)width;
    (void)height;
    return 0;
}

void evo_rmlui_render_webpage(uint32_t* fb, int w, int h) {
#if defined(EVO_AGC_DEVICE)
    if (EvoRmlApp::Instance().GlActive() && evo_hui_render_webpage(w, h)) {
        EvoRmlApp::Instance().NoteExternalDraw();
        return;
    }
#endif
    (void)fb;
    (void)w;
    (void)h;
}

void evo_rmlui_render_playback_osd(uint32_t* framebuffer, int width, int height) {
#if defined(EVO_AGC_DEVICE)
    if (EvoRmlApp::Instance().GlActive() && evo_hui_render_playback_osd(width, height)) {
        EvoRmlApp::Instance().NoteExternalDraw();
        return;
    }
#endif
    EvoRmlApp::Instance().RenderPlaybackOSD(framebuffer, width, height);
}

void evo_rmlui_update_dialog(const evo_rmlui_dialog_params_t* p) {
    if (!p) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_update_dialog(p);
#endif
    EvoDialogState state;
    state.eyebrow = p->eyebrow ? p->eyebrow : "";
    state.title = p->title ? p->title : "";
    state.detail = p->detail ? p->detail : "";
    state.progress_pct = p->progress_pct;
    state.focused_action = p->focused_action;

    for (int i = 0; i < p->action_count && i < 3; i++) {
        EvoDialogAction act;
        act.icon_path = p->actions[i].icon_path ? p->actions[i].icon_path : "../icons/btn_cross.png";
        act.label = p->actions[i].label ? p->actions[i].label : "";
        act.is_primary = (p->actions[i].is_primary != 0);
        state.actions.push_back(act);
    }

    EvoRmlApp::Instance().UpdateDialogState(state);
}

void evo_rmlui_render_dialog(uint32_t* framebuffer, int width, int height) {
#if defined(EVO_AGC_DEVICE)
    if (EvoRmlApp::Instance().GlActive() && evo_hui_render_dialog(width, height)) {
        EvoRmlApp::Instance().NoteExternalDialog();
        return;
    }
#endif
    EvoRmlApp::Instance().RenderDialog(framebuffer, width, height);
}

void evo_rmlui_update_toast(const evo_rmlui_toast_params_t* p) {
    if (!p) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_update_toast(p);
#endif
    EvoToastState state;
    state.title = p->title ? p->title : "";
    state.message = p->message ? p->message : "";
    state.kind = p->kind;
    state.visible = (p->visible != 0);
    state.alpha = p->alpha;
    state.slide = p->slide;

    EvoRmlApp::Instance().UpdateToastState(state);
}

void evo_rmlui_render_toast(uint32_t* framebuffer, int width, int height) {
#if defined(EVO_AGC_DEVICE)
    if (EvoRmlApp::Instance().GlActive() && evo_hui_render_toast(width, height)) {
        EvoRmlApp::Instance().NoteExternalToast();
        return;
    }
#endif
    EvoRmlApp::Instance().RenderToast(framebuffer, width, height);
}

/* #90: the rail over a provider screen - see EvoRmlApp::RenderNavOverlay. */
void evo_rmlui_render_nav_overlay(uint32_t* framebuffer, int width, int height) {
    EvoRmlApp::Instance().RenderNavOverlay(framebuffer, width, height);
}

void evo_rmlui_update_debug_overlay(int fps, int visible) {
    EvoRmlApp::Instance().UpdateDebugOverlay(fps, visible != 0);
}

void evo_rmlui_render_debug_overlay(uint32_t* framebuffer, int width, int height) {
    EvoRmlApp::Instance().RenderDebugOverlay(framebuffer, width, height);
}

void evo_rmlui_update_settings(const evo_rmlui_settings_params_t* p) {
    if (!p) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_update_settings(p);
#endif
    EvoSettingsState state;
    state.title = p->title ? p->title : "SETTINGS";
    state.subtitle = p->subtitle ? p->subtitle : "";
    state.counter = p->counter ? p->counter : "";
    state.rail_active_idx = p->rail_active_idx;
    state.rail_focused = (p->rail_focused != 0);
    state.section_active = p->section_active;
    state.sidebar_focused = (p->sidebar_focused != 0);

    for (int i = 0; i < p->row_count && i < EVO_RMLUI_SETTINGS_ROWS; i++) {
        EvoSettingsRow row;
        row.title = p->rows[i].title ? p->rows[i].title : "";
        row.detail = p->rows[i].detail ? p->rows[i].detail : "";
        row.icon_path = p->rows[i].icon_path ? p->rows[i].icon_path : "../icons/icon_settings.png";
        row.badge = p->rows[i].badge ? p->rows[i].badge : "";
        row.has_chevron = (p->rows[i].has_chevron != 0);
        row.is_focused = (p->rows[i].is_focused != 0);
        row.kind = p->rows[i].kind;
        row.toggle_on = (p->rows[i].toggle_on != 0);
        row.is_disabled = (p->rows[i].is_disabled != 0);
        state.rows.push_back(row);
    }

    EvoRmlApp::Instance().UpdateSettingsState(state);
}

void evo_rmlui_render_settings(uint32_t* framebuffer, int width, int height) {
#if defined(EVO_AGC_DEVICE)
    if (EvoRmlApp::Instance().GlActive() && evo_hui_render_settings(width, height)) {
        EvoRmlApp::Instance().NoteExternalDraw();
        return;
    }
#endif
    EvoRmlApp::Instance().RenderSettings(framebuffer, width, height);
}

void evo_rmlui_update_about(const evo_rmlui_about_params_t* p) {
    if (!p) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_update_about(p);
#endif
    EvoAboutState state;
    state.app_name = p->app_name ? p->app_name : "EVO PLAYER PRO";
    state.version = p->version ? p->version : "";
    state.build_tag = p->build_tag ? p->build_tag : "PS5 HOMEBREW";
    state.tagline = p->tagline ? p->tagline : "";
    state.themes_info = p->themes_info ? p->themes_info : "";
    state.action_focused = (p->action_focused != 0);

    EvoRmlApp::Instance().UpdateAboutState(state);
}

void evo_rmlui_render_about(uint32_t* framebuffer, int width, int height) {
#if defined(EVO_AGC_DEVICE)
    if (EvoRmlApp::Instance().GlActive() && evo_hui_render_about(width, height)) {
        EvoRmlApp::Instance().NoteExternalDraw();
        return;
    }
#endif
    EvoRmlApp::Instance().RenderAbout(framebuffer, width, height);
}

void evo_rmlui_render_closed(uint32_t* framebuffer, int width, int height) {
#if defined(EVO_AGC_DEVICE)
    if (EvoRmlApp::Instance().GlActive() && evo_hui_render_closed(width, height)) {
        EvoRmlApp::Instance().NoteExternalDraw();
        return;
    }
#endif
    EvoRmlApp::Instance().RenderClosed(framebuffer, width, height);
}

void evo_rmlui_update_subtitles(const evo_rmlui_subtitles_params_t* p) {
    if (!p) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_update_subtitles(p);
#endif
    EvoSubtitlesState state;
    state.eyebrow = p->eyebrow ? p->eyebrow : "SUBTITLES & CLOSED CAPTIONS";
    state.title = p->title ? p->title : "SELECT SUBTITLE TRACK";
    state.size_str = p->size_str ? p->size_str : "MEDIUM";
    state.size2_str = p->size2_str ? p->size2_str : "MEDIUM";
    state.sync_str = p->sync_str ? p->sync_str : "";
    state.sync2_str = p->sync2_str ? p->sync2_str : "";
    state.cue_str = p->cue_str ? p->cue_str : "";
    state.preview_text = p->preview_text ? p->preview_text : "";
    state.preview_text2 = p->preview_text2 ? p->preview_text2 : "";
    state.preview_face = p->preview_face;
    state.preview_face2 = p->preview_face2;
    state.has_secondary = (p->has_secondary != 0);
    state.secondary_position = p->secondary_position;
    state.secondary_color = p->secondary_color;
    state.primary_color = p->primary_color;

    for (int i = 0; i < p->track_count && i < 6; i++) {
        EvoSubtitlesTrack trk;
        trk.label = p->tracks[i].label ? p->tracks[i].label : "";
        trk.detail = p->tracks[i].detail ? p->tracks[i].detail : "";
        trk.is_current = (p->tracks[i].is_current != 0);
        trk.is_focused = (p->tracks[i].is_focused != 0);
        trk.is_action = (p->tracks[i].is_action != 0);
        trk.is_disabled = (p->tracks[i].is_disabled != 0);
        trk.tag = p->tracks[i].tag ? p->tracks[i].tag : "";
        state.tracks.push_back(trk);
    }

    EvoRmlApp::Instance().UpdateSubtitlesState(state);
}

void evo_rmlui_render_subtitles(uint32_t* framebuffer, int width, int height) {
#if defined(EVO_AGC_DEVICE)
    if (EvoRmlApp::Instance().GlActive() && evo_hui_render_subtitles(width, height)) {
        EvoRmlApp::Instance().NoteExternalDraw();
        return;
    }
#endif
    EvoRmlApp::Instance().RenderSubtitles(framebuffer, width, height);
}

void evo_rmlui_update_mediainfo(const evo_rmlui_mediainfo_params_t* p) {
    if (!p) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_update_mediainfo(p);
#endif
    EvoMediaInfoState state;
    char cleanPath[512];
    state.title = p->title ? p->title : "";
    state.path = p->path ? evo_url_sanitize(p->path, cleanPath, sizeof(cleanPath)) : "";
    state.res_badge = p->res_badge ? p->res_badge : "";
    state.hdr_badge = p->hdr_badge ? p->hdr_badge : "";
    state.codec_badge = p->codec_badge ? p->codec_badge : "";
    state.fps_badge = p->fps_badge ? p->fps_badge : "";
    state.container = p->container ? p->container : "";
    state.file_size = p->file_size ? p->file_size : "";
    state.duration = p->duration ? p->duration : "";
    state.video_codec = p->video_codec ? p->video_codec : "";
    state.resolution = p->resolution ? p->resolution : "";
    state.color_hdr = p->color_hdr ? p->color_hdr : "";
    state.audio_codec = p->audio_codec ? p->audio_codec : "";
    state.channels = p->channels ? p->channels : "";
    state.sample_rate = p->sample_rate ? p->sample_rate : "";
    state.subtitles = p->subtitles ? p->subtitles : "";
    state.output = p->output ? p->output : "";
    state.renderer = p->renderer ? p->renderer : "";
    state.upscaler = p->upscaler ? p->upscaler : "";
    state.motion_smoothing = p->motion_smoothing ? p->motion_smoothing : "";
    state.decoder = p->decoder ? p->decoder : "";

    EvoRmlApp::Instance().UpdateMediaInfoState(state);
}

void evo_rmlui_render_mediainfo(uint32_t* framebuffer, int width, int height) {
#if defined(EVO_AGC_DEVICE)
    if (EvoRmlApp::Instance().GlActive() && evo_hui_render_mediainfo(width, height)) {
        EvoRmlApp::Instance().NoteExternalDraw();
        return;
    }
#endif
    EvoRmlApp::Instance().RenderMediaInfo(framebuffer, width, height);
}

void evo_rmlui_set_theme(const evo_rmlui_theme_t* t) {
    if (!t) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_set_theme(t);
#endif
    EvoThemeColors colors;
    colors.name = t->name ? t->name : "MIDNIGHT";
    colors.bg_top = t->bg_top;
    colors.bg_bottom = t->bg_bottom;
    colors.surface = t->surface;
    colors.surface_sel = t->surface_sel;
    colors.border = t->border;
    colors.border_sel = t->border_sel;
    colors.accent = t->accent;
    colors.accent_soft = t->accent_soft;
    colors.accent_alt = t->accent_alt;
    colors.text_primary = t->text_primary;
    colors.text_secondary = t->text_secondary;
    colors.text_muted = t->text_muted;
    EvoRmlApp::Instance().SetTheme(colors);
}

void evo_rmlui_update_nav(const evo_rmlui_nav_params_t* p) {
    if (!p) return;
#if defined(EVO_AGC_DEVICE)
    evo_hui_update_nav(p);
#endif
    EvoNavState state;
    state.active_section = p->active_section;
    state.rail_focused   = (p->rail_focused != 0);
    state.cursor_index   = p->cursor_index;
    state.visible        = (p->visible != 0);
    state.fps            = p->fps;
    state.show_fps       = p->show_fps;
    state.storage_locked = p->storage_locked;
    EvoRmlApp::Instance().UpdateNavState(state);
}

} // extern "C"

