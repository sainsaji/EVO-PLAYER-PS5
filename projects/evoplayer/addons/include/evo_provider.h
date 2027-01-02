/*
 * evo_provider.h — the provider seam (#90).
 *
 * A provider is a source of playable media that is not the USB stick: Emby,
 * Jellyfin, an IPTV playlist, a debrid link resolver. This header is the only
 * thing EVO's player knows about any of them.
 *
 * THE SPLIT THIS HEADER EXISTS TO ENFORCE
 *
 * The 0.6/0.7 Emby integration was wrong because EVO drew a bespoke screen for
 * it: a nine-row D-pad list that looked like EVO and nothing like Emby, and
 * that had to be rewritten by hand for every new source. So a provider is now
 * two halves with a hard line between them:
 *
 *   logic  - this vtable, compiled into the app module. Auth, catalog, search,
 *            link resolution, progress reporting. C, in-binary, trusted.
 *   look   - the provider's OWN .rml/.rcss bundle, fetched at runtime over
 *            HTTP and cached under /data/evoplayer/providers/<id>/. Markup and
 *            styling only; see evo_provider_bundle.h.
 *
 * The logic half publishes a data model. The downloaded markup binds to it by
 * name and never references an EVO element id. Arbitrary third-party *code*
 * therefore never reaches the console, while the presentation is genuinely the
 * service's own. EVO supplies playback, not presentation.
 *
 * ASYNC SHAPE
 *
 * Every call that touches the network returns immediately and completes
 * through a callback delivered on the main thread by evo_net_poll(), which
 * Application.cpp already pumps once per frame. Nothing in here may block the
 * 60 fps loop, and nothing in here may be called from the demux or decode
 * threads.
 *
 * The callback fires exactly once per accepted call. A negative return means
 * the call was NOT accepted and the callback will never fire, so the caller
 * still owns whatever it was going to free in there.
 */
#ifndef EVO_PROVIDER_H
#define EVO_PROVIDER_H

#include <stddef.h>
#include <stdint.h>

#include "evo_addon.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Bumped when this header changes in a way a UI bundle can see: a new data
 * model field, a renamed one, a changed event contract. A bundle declares the
 * minimum it needs in its manifest and is refused if this is lower. Adding a
 * capability bit or a new optional vtable slot does not need a bump; removing
 * or renaming anything does.
 */
#define EVO_PROVIDER_API_VERSION 1

/* A provider id is a directory name under /data/evoplayer/providers/, so it is
 * deliberately narrow: lowercase ASCII, digits, '-' and '_'. Validated by
 * evo_provider_id_valid() rather than trusted. */
#define EVO_PROVIDER_MAX_ID       24

/*
 * URLs get 2048 to match evo_net's limit. A resolved Emby stream URL carries
 * an api_key, a debrid URL carries a signed token and an expiry, and an IPTV
 * playlist entry can be an arbitrarily deep CDN path - 512, which is what
 * evo_addon.h's stream_url still is, truncated all three into a valid-looking
 * request for the wrong resource.
 */
#define EVO_PROVIDER_MAX_URL      2048

/* Per-item text. Sized from what the five target services actually return,
 * not from round numbers: Emby titles run long, IPTV channel names do not. */
#define EVO_PROVIDER_MAX_ITEM_ID  160
#define EVO_PROVIDER_MAX_TITLE    192
#define EVO_PROVIDER_MAX_SUBTITLE 160
#define EVO_PROVIDER_MAX_OVERVIEW 320
#define EVO_PROVIDER_MAX_ART_URL  384

/* One page. 500 is the figure #90's hardware checklist names ("a 500+ channel
 * playlist - frame rate holds with a data-bound list"), so it is the page size
 * rather than an arbitrary cap; longer catalogs page. */
#define EVO_PROVIDER_PAGE_MAX     512

/* ------------------------------------------------------------------------- */
/* Capabilities                                                              */
/* ------------------------------------------------------------------------- */
/*
 * What a provider actually implements. This is what lets Torbox and
 * Real-Debrid sit behind the same vtable as Emby: they contribute no catalog
 * at all, only RESOLVE, and the registry's resolver chain hands them a catalog
 * item from somewhere else to turn into a playable URL.
 *
 * A vtable slot may be NULL exactly when its capability bit is clear. The
 * registry checks this at registration time so a mismatch is a startup error
 * rather than a null call later.
 */
typedef enum {
    EVO_PROVIDER_CAP_CATALOG  = 1u << 0,  /* list_catalog     */
    EVO_PROVIDER_CAP_SEARCH   = 1u << 1,  /* search           */
    EVO_PROVIDER_CAP_RESOLVE  = 1u << 2,  /* resolve          */
    EVO_PROVIDER_CAP_PROGRESS = 1u << 3,  /* report_progress  */
    EVO_PROVIDER_CAP_AUTH     = 1u << 4,  /* auth             */
    EVO_PROVIDER_CAP_UI       = 1u << 5,  /* ui_bundle_url    */
    /* The catalog contains live streams: no duration, not seekable. The OSD,
     * the resume store and the seek path all assume a seekable file, so this
     * has to be visible to the player and not inferred from a failed seek. */
    EVO_PROVIDER_CAP_LIVE     = 1u << 6,
    /* get_source / set_source: the provider can be pointed at a different
     * source at runtime, from a UI, and persists it itself. */
    EVO_PROVIDER_CAP_CONFIG   = 1u << 7,
    /* web_ui_url: the provider's UI is its own website, opened in the
     * system browser beside the rail (evo_webui.c, #101) instead of an RmlUi
     * bundle. The site's player is rerouted to EVO's. */
    EVO_PROVIDER_CAP_WEBUI    = 1u << 8,
    /* resolve returns alternatives the user should choose between (an addon's
     * list of sources), so the stream picker opens whatever the setting says. */
    EVO_PROVIDER_CAP_PICK     = 1u << 9
} evo_provider_caps_t;

/* ------------------------------------------------------------------------- */
/* Data model                                                                */
/* ------------------------------------------------------------------------- */

/*
 * One playable representation of an item.
 *
 * A single Emby movie is one choice. An IPTV channel with three bitrate
 * variants is three. A debrid magnet is one choice with needs_resolver set,
 * which the resolver chain then replaces with the real thing.
 */
typedef struct evo_stream_choice {
    char    url[EVO_PROVIDER_MAX_URL];
    char    label[256];         /* "1080p", "Direct", "Original", or a media server's whole
                                 * cleaned source name - shown as-is */
    char    container[16];      /* "mkv", "mp4", "ts", "m3u8" - hint, not truth */
    char    video_codec[16];
    char    audio_codec[16];
    int     width;
    int     height;
    int64_t bitrate_bps;        /* 0 if unknown */
    int64_t size_bytes;         /* 0 if unknown or live */
    char    video_range[16];    /* "SDR", "HDR10", "HDR10+", "HLG", "Dolby Vision"; "" unknown */
    int     audio_channels;     /* 0 if unknown */

    /* What a picker can show about this stream beyond the label, one fact per
     * line as "Name\tValue\n" ("Quality\t4K\nSize\t6.28 GB\n"). Empty when the
     * provider has nothing more than the label. */
    char    facts[640];

    /* No duration, not seekable. Set from EVO_PROVIDER_CAP_LIVE providers and
     * from any HLS playlist with no EXT-X-ENDLIST. */
    int     is_live;

    /*
     * This URL is not yet playable - it is a magnet, a hoster page or a
     * provider-internal handle that a RESOLVE-capable provider must turn into
     * an http(s) URL. evo_provider_resolve_chain() does that; nothing should
     * hand a choice with this set to the player.
     */
    int     needs_resolver;

    /* Request headers the stream needs ("Name: value\r\n" each; Stremio's
     * behaviorHints.proxyHeaders.request). Empty for a plain link. */
    char    headers[1024];

    /* A text subtitle file that belongs to this stream (a media server's
     * sidecar), fetched and loaded when it plays. "" = none. */
    char    sub_url[1024];

    /* An automatic alternative, not a version the user would pick: tried when
     * the listed ones fail to open, and left out of a picker that has only one
     * real version (a media server's transcode). */
    int     fallback;
} evo_stream_choice_t;

/*
 * One catalog row.
 *
 * `id` is opaque. It is whatever the provider needs to identify the item again
 * and EVO must never parse, split or build one. That is the difference from
 * BrowserEntry's fullPath, which is a filesystem path the browser happily
 * manipulates - a remote item has no path.
 */
typedef struct evo_provider_item {
    char    id[EVO_PROVIDER_MAX_ITEM_ID];
    char    parent_id[EVO_PROVIDER_MAX_ITEM_ID];
    char    title[EVO_PROVIDER_MAX_TITLE];
    char    subtitle[EVO_PROVIDER_MAX_SUBTITLE];  /* year, group-title, S01E02 */
    char    overview[EVO_PROVIDER_MAX_OVERVIEW];
    char    art_url[EVO_PROVIDER_MAX_ART_URL];    /* poster / channel logo */
    char    backdrop_url[EVO_PROVIDER_MAX_ART_URL];   /* wide image behind the shelves */
    char    logo_url[EVO_PROVIDER_MAX_ART_URL];       /* title logo (transparent PNG) */
    char    art_alt_url[EVO_PROVIDER_MAX_ART_URL];    /* tried once if art_url fails (404, not an image) */
    char    rating[12];         /* "7.8": the Details block on the shelves; empty = no pill */
    char    cert[16];           /* "PG-13" */
    char    facts[96];          /* "2025 · 2h 04m · Drama, Romance"; empty = use subtitle */

    int64_t duration_sec;       /* 0 for a folder or a live stream */
    int64_t resume_pos_sec;     /* 0 if none */

    evo_media_kind_t kind;
    int     is_folder;
    int     is_live;
    int     played;             /* the service marks it watched */
    int     favorite;           /* the service marks it a favourite */
    int     detail;             /* Cross opens the detail page (#221): 1 a movie, 2 a TV show (a folder), 0 plain open */

    /* Now-and-next, when the provider has an EPG. Empty otherwise. A full
     * XMLTV grid is explicitly out of #90's scope; two strings are not. */
    char    now_title[128];
    char    next_title[128];
} evo_provider_item_t;

/* ------------------------------------------------------------------------- */
/* Callbacks                                                                 */
/* ------------------------------------------------------------------------- */
/*
 * All three are delivered on the main thread from evo_net_poll(). The arrays
 * they receive are owned by the caller of the callback and are valid only for
 * the duration of the call - copy what you need.
 *
 * `ok` is 0 on failure, and `msg`/`count` then describe why: a failed call
 * still fires its callback exactly once, so a UI waiting on one can always
 * leave its loading state.
 */
typedef void (*evo_provider_auth_cb)(int ok, const char *msg, void *ud);

/* `has_more` is 1 when a further page exists for the same parent_id/query. */
typedef void (*evo_provider_items_cb)(int ok,
                                      const evo_provider_item_t *items,
                                      int count,
                                      int has_more,
                                      void *ud);

/* An item action finished (ok 0 = the server refused or was unreachable). */
typedef void (*evo_provider_done_cb)(int ok, const char *msg, void *ud);   /* msg: what to tell the user, or NULL */

/* A stretch of the item the service knows: its intro, or the credits. */
typedef enum { EVO_SEGMENT_INTRO = 1, EVO_SEGMENT_OUTRO = 2 } evo_segment_kind_t;
typedef struct evo_provider_segment {
    int    kind;                /* evo_segment_kind_t */
    double start_sec;
    double end_sec;             /* very large = to the end */
} evo_provider_segment_t;
typedef void (*evo_provider_segments_cb)(int ok, const evo_provider_segment_t *segs, int count, void *ud);
/* The episode after this one. */
typedef void (*evo_provider_next_cb)(int ok, const char *item_id, const char *title, void *ud);

/* One row of a provider-built side panel (details and cast, browse options).
 * An empty id is information only; "panel:<kind>" opens another panel; any
 * other id is handed back to item_action. */
typedef struct evo_provider_row {
    char id[64];
    char title[96];
    char detail[160];
    char art_url[EVO_PROVIDER_MAX_ART_URL];   /* a headshot, "" = none */
    /* "cast" on a person of a "details" panel (title = name, detail = role,
     * "" when the service gives none), "" on every other row. The movie
     * detail page reads the cast grid from these. */
    char group[8];
} evo_provider_row_t;
typedef void (*evo_provider_rows_cb)(int ok, const evo_provider_row_t *rows, int count, void *ud);

typedef void (*evo_provider_resolve_cb)(int ok,
                                        const evo_stream_choice_t *choices,
                                        int count,
                                        void *ud);

/* Quick Connect (Jellyfin): the code to show, then the poll's verdict -
 * state 1 signed in, 0 still waiting for approval, -1 failed (msg says why). */
typedef void (*evo_provider_qc_code_cb)(int ok, const char *code, void *ud);
typedef void (*evo_provider_qc_cb)(int state, const char *msg, void *ud);

/* Playback state handed to report_progress. */
typedef enum {
    EVO_PROVIDER_PLAY_START  = 0,
    EVO_PROVIDER_PLAY_UPDATE = 1,
    EVO_PROVIDER_PLAY_STOP   = 2
} evo_provider_play_state_t;

/* Whether playback is paused right now, for progress reports (set by the
 * player each tick, read by the provider that reports). */
void evo_provider_set_paused(int paused);
int  evo_provider_is_paused(void);

/* ------------------------------------------------------------------------- */
/* The vtable                                                                */
/* ------------------------------------------------------------------------- */

typedef struct evo_provider {
    /* Identity. All three are static strings owned by the provider's TU. */
    const char *id;             /* "iptv", "emby" - see EVO_PROVIDER_MAX_ID  */
    const char *name;           /* "IPTV", "Emby" - shown to the user        */
    const char *icon;           /* asset name under assets/icons/, or NULL   */

    uint32_t    caps;           /* evo_provider_caps_t bits                  */
    int         api_version;    /* EVO_PROVIDER_API_VERSION at compile time  */

    /*
     * init/shutdown are called once each by the registry. init() loads
     * persisted credentials and must not touch the network - it runs during
     * boot, before the self-unjail has necessarily opened /data, and a DNS
     * lookup there would stall the splash.
     */
    int  (*init)(void);
    void (*shutdown)(void);

    /* 1 when there are enough credentials to try. A provider that needs no
     * credentials (a public M3U URL that is already set) returns 1. */
    int  (*is_configured)(void);

    /* CAP_AUTH. Exchange stored credentials for a session. */
    int  (*auth)(evo_provider_auth_cb cb, void *ud);

    /*
     * CAP_CATALOG. `parent_id` NULL or "" means the root. `page` is 0-based.
     * A provider with no paging ignores `page` and reports has_more = 0.
     */
    int  (*list_catalog)(const char *parent_id, int page,
                         evo_provider_items_cb cb, void *ud);

    /* CAP_SEARCH. */
    int  (*search)(const char *query, int page,
                   evo_provider_items_cb cb, void *ud);

    /*
     * CAP_RESOLVE. Turn an item id into the playable choices for it, best
     * first. This is the slot that makes a debrid provider fit: it implements
     * only this, and the id it is handed came from someone else's catalog.
     */
    int  (*resolve)(const char *item_id,
                    evo_provider_resolve_cb cb, void *ud);

    /* CAP_PROGRESS. Fire-and-forget; no callback, never fails visibly. */
    void (*report_progress)(const char *item_id, int64_t pos_sec,
                            int64_t dur_sec, evo_provider_play_state_t state);

    /*
     * Optional. The choice from this provider's resolve that is about to
     * play - the user's pick, or the automatic one. A media server reports
     * progress against the version that plays (MediaSourceId), which only the
     * choice says; item_id stays the catalog id so resume and Recent keys do
     * not split per version. Called on the main thread before playback opens.
     */
    void (*stream_chosen)(const char *item_id, const evo_stream_choice_t *choice);

    /*
     * CAP_UI. Where this provider's UI bundle lives, or NULL to use the
     * embedded fallback skin. A static string, or a pointer into the
     * provider's own config buffer - read immediately, do not stash.
     */
    const char *(*ui_bundle_url)(void);

    /*
     * CAP_CONFIG. The provider's PRIMARY source string, as one line of text a
     * user can type: an M3U URL for IPTV, a server host for Emby.
     *
     * This exists so the generic provider screen can offer "point this at your
     * service" without knowing which provider it is hosting - the host must not
     * include a provider-specific header, or the seam is gone. It is
     * deliberately one string and not a config schema: anything richer (an
     * Xtream host/user/password triple, Emby credentials) belongs in that
     * provider's own setup screen, which is a separate story.
     *
     * set_source persists the value itself and invalidates whatever it had
     * cached, so the next list_catalog re-reads from the new source. Returns 0
     * on success.
     */
    const char *(*get_source)(void);
    int         (*set_source)(const char *value);

    /*
     * CAP_WEBUI. The site to open, as http[s]://<host>:<port> with no path, or
     * NULL / "" while it is not set up. Read immediately, do not stash.
     */
    const char *(*web_ui_url)(void);
    /* CAP_WEBUI. The page to open on that site ("/web/index.html" for a media
     * server, "/" for a single-page app); NULL means "/". */
    const char *web_ui_path;
    /* CAP_WEBUI. Which evo_webui.c hook profile catches this site's player:
     * NULL for the media-server one (Emby/Jellyfin stream URLs), "nuvio" for
     * Nuvio's #player / #videoPlayer. */
    const char *web_ui_hook;

    /*
     * Optional, CAP_AUTH: an interactive sign-in for a provider whose session
     * belongs to a user account (Emby, Jellyfin). The provider screen asks for
     * a user name (pre-filled from suggest_user) and a password on EVO's own
     * keyboard, then calls sign_in, which persists the session itself.
     * needs_sign_in is 1 while there is no session to browse with.
     */
    int  (*needs_sign_in)(void);
    int  (*suggest_user)(void (*cb)(const char *name, void *ud), void *ud);
    int  (*sign_in)(const char *user, const char *password,
                    evo_provider_auth_cb cb, void *ud);

    /*
     * Optional: sign in by approving a short code in another app (Jellyfin's
     * Quick Connect) instead of typing a password with the D-pad. qc_start
     * asks for a code; the screen shows it and calls qc_poll every few
     * seconds until it reports 1 (signed in, session saved) or -1.
     */
    int  (*qc_start)(evo_provider_qc_code_cb cb, void *ud);
    int  (*qc_poll)(evo_provider_qc_cb cb, void *ud);
    /* Optional: the user backed out of the code screen; drop the pending code. */
    void (*qc_cancel)(void);

    /*
     * Optional. The embedded document family this provider renders with:
     * "mediaserver" loads rml/mediaserver.rml bound to the data model of that
     * name, so providers that share a shape (Emby, Jellyfin) share a document.
     * NULL looks for rml/<id>.rml, as before.
     */
    const char *ui_embedded;

    /*
     * Optional, for providers with an account. is_signed_in: 1 while a login
     * or session is stored. sign_out: forget it (a media server keeps its
     * address, so signing in again needs only the user); persisted at once.
     * The ONLY way a provider's login is removed - opening a setup screen or
     * pressing Back never does.
     */
    int  (*is_signed_in)(void);
    void (*sign_out)(void);

    /*
     * Optional. Do something to one catalog item on the service: action is
     * "played", "unplayed", "fav" or "unfav". NULL = the provider has none, and
     * the screen offers no item menu. cb fires once, on the main thread.
     */
    int  (*item_action)(const char *item_id, const char *action,
                        evo_provider_done_cb cb, void *ud);

    /* Optional. The intro / credits of an item, and its next episode, so the
     * player can offer "skip" and carry on to the next one. */
    int  (*segments)(const char *item_id, evo_provider_segments_cb cb, void *ud);
    int  (*next_item)(const char *item_id, evo_provider_next_cb cb, void *ud);

    /* Optional. Rows for a side panel: kind "details" (facts and cast of an
     * item), "browse" (sort / filter / genre of the level `item_id` names) or
     * "genres". */
    int  (*panel)(const char *item_id, const char *kind, evo_provider_rows_cb cb, void *ud);
} evo_provider_t;

/* ------------------------------------------------------------------------- */
/* Registry (evo_provider_mgr.c)                                             */
/* ------------------------------------------------------------------------- */

/*
 * Bring up the static table of compiled-in providers: validate each vtable
 * against its capability bits, call init(), and load the per-provider enable
 * flags from the store. Safe to call twice.
 *
 * Returns the number of providers registered, or negative if the table itself
 * is malformed (a duplicate id, an invalid id, a capability with a NULL slot)
 * - which is a programming error in this repo, not a runtime condition.
 */
int  evo_provider_mgr_init(void);
void evo_provider_mgr_shutdown(void);

/*
 * Re-read every provider's persisted config.
 *
 * The app module boots with /data closed and only reaches its real data root
 * once evo_jailbreak_self() lands, which can be several seconds in. Everything
 * loaded before that came from the transient /download0 fallback (#46), so the
 * providers have to be told to look again - the same reason recent_load() and
 * the settings service are re-run at that point.
 *
 * Does NOT re-run the vtable validation or re-create anything; it is init()
 * again plus a fresh read of the enable flags.
 */
void evo_provider_mgr_rebind(void);

int  evo_provider_count(void);
const evo_provider_t *evo_provider_at(int index);

/* #398: providers added while EVO runs (`source` plugins), listed after the
 * compiled-in ones and always enabled. The vtable must stay valid for the
 * life of the process. 0 added, -1 refused (bad vtable, id taken, full).
 * Main thread. */
int  evo_provider_register_dynamic(const evo_provider_t *p);
void evo_provider_unregister_dynamic(const char *id);
const evo_provider_t *evo_provider_find(const char *id);

/*
 * How many rows the caller will show, set around one list_catalog call (0 =
 * no limit, the default). A home shelf shows 24 posters; a provider that pages
 * may ask its server for that many on page 0 instead of a whole page. Others
 * ignore it.
 */
void evo_provider_set_row_limit(int rows);
int  evo_provider_row_limit(void);

/* 1 when `id` is safe to use as a directory name. Everything that builds a
 * path from a provider id goes through this first. */
int  evo_provider_id_valid(const char *id);

/*
 * Per-provider enable, persisted in the store next to the credentials. A
 * provider that is compiled in but disabled is invisible to the UI and its
 * vtable is never called.
 */
int  evo_provider_is_enabled(const char *id);

/*
 * #101: parse a web-UI provider's source - "[http[s]://]<host>[:<port>][/]" -
 * into a host (a name or an IPv4 address), a port and *tls (1 for https).
 * With no port: default_port for http (a media server's own port), 443 for
 * https (the usual reverse-proxied deployment). Returns 0 on success.
 */
int  evo_provider_parse_web_source(const char *value, char *host, size_t host_cap,
                                   int *port, int *tls, int default_port);
void evo_provider_set_enabled(const char *id, int enabled);
int  evo_provider_save_state(void);

/*
 * The resolver chain.
 *
 * Resolve `item_id` from `provider_id`, then - if the best choice comes back
 * with needs_resolver set - hand that choice's url to each enabled
 * RESOLVE-capable provider in turn until one returns something playable. That
 * is how a Stremio-style magnet from one catalog becomes a Real-Debrid HTTP
 * URL, without either provider knowing the other exists.
 *
 * The callback fires once, with the final playable choices or ok = 0.
 */
int  evo_provider_resolve_chain(const char *provider_id,
                                const char *item_id,
                                evo_provider_resolve_cb cb,
                                void *ud);

/* ------------------------------------------------------------------------- */
/* Helpers shared by provider implementations                                */
/* ------------------------------------------------------------------------- */

/* Zero an item and set the fields that have a non-zero sane default. */
void evo_provider_item_clear(evo_provider_item_t *it);
void evo_provider_stream_choice_clear(evo_stream_choice_t *c);

/*
 * Percent-encode `in` into `out` for use inside a URL query value. Returns the
 * length written, or negative on overflow. Providers build query strings by
 * hand and a raw '&' or space in a search term or a channel name otherwise
 * produces a different request than the one intended.
 */
int  evo_provider_url_escape(const char *in, char *out, size_t out_sz);

/* Feed XMLTV EPG data directly to IPTV provider */
int  provider_iptv_feed_xmltv(const char *body, size_t len);

/* The guide URL the user typed ("" = automatic), set it (empty = automatic,
 * persisted, reloads now), and a one-line reason for the empty guide panel. */
const char *provider_iptv_xmltv_url(void);
void        provider_iptv_set_xmltv(const char *url);
const char *provider_iptv_epg_status(void);

/* Per-playlist guide choice. pin("") = automatic. Returns -1 with no playlist. */
int         provider_iptv_pin_guide(const char *url);
const char *provider_iptv_pinned_guide(void);

/* For the Live TV options panel. */
int         provider_iptv_epg_needs_setup(void);
int         provider_iptv_channel_count(void);
/* #180: entries the last playlist parse skipped (no address, stray text). */
int         provider_iptv_skipped_count(void);
const char *provider_iptv_playlist_name(void);
const char *provider_iptv_guide_in_use(void);
int         provider_iptv_guide_matched(void);
int         provider_iptv_guide_coverage(const char *url);   /* -1 = never tried */
long long   provider_iptv_guide_age(void);                   /* -1 = local/unknown */
void        provider_iptv_refresh_guide(void);
int         provider_iptv_take_guide_notice(char *out, size_t sz);
int         provider_iptv_usb_guides(char out[][512], int max);

#ifdef __cplusplus
}
#endif

#endif /* EVO_PROVIDER_H */
