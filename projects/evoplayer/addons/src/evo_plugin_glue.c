/*
 * evo_plugin_glue - the EVO side of the plugin host services (#397): HTTP
 * through evo_net (its connect deadline and read timeouts bound every call),
 * lines into evo.log, toasts. Kept out of evo_plugin_host.c so the registry
 * links in the host tests with fakes instead.
 */
#include "evo_plugin.h"

#include <string.h>

#include "evo_boot_log.h"
#include "evo_data_path.h"
#include "evo_net.h"
#include "evo_toast.h"

#ifndef EVO_PLAYER_VERSION
#define EVO_PLAYER_VERSION "0.0.0"
#endif

static int glue_http(const char *method, const char *url, const char *body,
                     const char **headers, int header_count,
                     char **out_body, size_t *out_len, int *out_status)
{
    if (strcmp(method, "POST") == 0)
        return evo_net_http_post_sync(url, body ? body : "", headers, header_count,
                                      out_body, out_len, out_status);
    return evo_net_http_get_sync(url, headers, header_count, out_body, out_len, out_status);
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
    evo_plugin_ops_t ops = {glue_http, glue_log, glue_toast, ver};
    const int n = evo_plugins_init(&ops);
    evo_boot_log("plugins: %d found in %s", n, evo_data_path("plugins"));
    evo_plugin_events_app_started(ver);
}
