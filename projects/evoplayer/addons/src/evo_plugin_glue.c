/*
 * evo_plugin_glue - the EVO side of the plugin host services (#397): HTTP
 * through evo_net (its connect deadline and read timeouts bound every call),
 * lines into evo.log, toasts. Kept out of evo_plugin_host.c so the registry
 * links in the host tests with fakes instead.
 */
#include "evo_plugin.h"

#include <stdio.h>
#include <string.h>

#include "evo_boot_log.h"
#include "evo_data_path.h"
#include "evo_net.h"
#include "evo_toast.h"
#include "evo_websub.h"
#include "evo_provider.h"

#ifndef EVO_PLAYER_VERSION
#define EVO_PLAYER_VERSION "0.0.0"
#endif

static int glue_http(const char *method, const char *url, const char *body,
                     const char **headers, int header_count,
                     char **out_body, size_t *out_len, int *out_status)
{
    int rc;
    if (strcmp(method, "POST") == 0)
        rc = evo_net_http_post_sync(url, body ? body : "", headers, header_count,
                                    out_body, out_len, out_status);
    else
        rc = evo_net_http_get_sync(url, headers, header_count, out_body, out_len, out_status);
    /* An HTTP error status is an answer: the plugin gets {ok = false, status}
     * (e.g. 406 = OpenSubtitles' daily limit), not nil. */
    if (rc == EVO_NET_ERR_HTTP && out_status && *out_status >= 400) rc = 0;
    return rc;
}

static void glue_log(const char *id, int level, const char *msg)
{
    if (level <= 0) evo_boot_log("[plugin %s] %s", id ? id : "?", msg);
    else evo_log_level(level, "[plugin %s] %s", id ? id : "?", msg);
}

static void glue_toast(const char *title, const char *msg) { toast(title, msg); }

static int s_started;

void evo_plugins_start_evo(void)
{
    if (s_started) return;
    s_started = 1;
    /* VERSION says "v0.14.5"; semver (and min_evo) has no leading v */
    const char *ver = EVO_PLAYER_VERSION;
    if (ver[0] == 'v' || ver[0] == 'V') ++ver;
    evo_plugin_ops_t ops = {glue_http, glue_log, glue_toast, ver, evo_websub_secret};
    const int b = evo_plugins_register_bundled();
    /* #401: the providers in EVO's own code, listed as native built-ins */
    for (int i = 0; i < evo_provider_count(); ++i) {
        const evo_provider_t *p = evo_provider_at(i);
        if (!p || !p->id || !p->name) continue;
        char icon[128], desc[192];
        snprintf(icon, sizeof icon, "../icons/%s", p->icon ? p->icon : "icon_tv.png");
        snprintf(desc, sizeof desc, "%s support, built into EVO's own code. Switch it off to hide %s everywhere.",
                 p->name, p->name);
        evo_plugins_add_native(p->id, p->name, desc, icon);
    }
    const int n = evo_plugins_init(&ops);
    evo_boot_log("plugins: %d built in", b);
    evo_boot_log("plugins: %d found in %s", n, evo_data_path("plugins"));
    evo_plugin_events_app_started(ver);
}
