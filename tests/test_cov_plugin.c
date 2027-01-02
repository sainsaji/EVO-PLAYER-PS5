/*
 * Lua plugins (#397): manifest parsing, semver, the network permission, the
 * sandbox, the instruction and memory limits, the evo table, and the registry
 * end to end (folders on disk, worker threads, results on the polling thread).
 */
#include "evo_plugin.h"
#include "evo_plugin_source.h"
#include "evo_plugin_market.h"
#include "cJSON.h"
#include "evo_theme.h"
#include "evo_audio_dsp.h"
#include <math.h>

#include <zlib.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern int g_tests_run;
extern int g_tests_passed;
extern int g_tests_failed;

#define TEST_START(name) do { g_tests_run++; printf("  RUN  %-50s", name); fflush(stdout); } while (0)
#define TEST_PASS() do { g_tests_passed++; printf(" [ PASS ]\n"); } while (0)
#define TEST_FAIL(reason) do { g_tests_failed++; printf(" [ FAIL ] (%s at line %d)\n", reason, __LINE__); } while (0)
#define TEST_ASSERT(cond, reason) do { if (!(cond)) { TEST_FAIL(reason); return; } } while (0)

/* ---- fakes ------------------------------------------------------------- */

static int  g_http_calls;
static char g_http_last_url[256];
static char g_http_last_hdr[128];
static int fake_http(const char *method, const char *url, const char *body, const char **headers,
                     int nh, char **out, size_t *out_len, int *status)
{
    (void)method; (void)body;
    ++g_http_calls;
    snprintf(g_http_last_url, sizeof g_http_last_url, "%s", url);
    g_http_last_hdr[0] = 0;
    if (nh > 0) snprintf(g_http_last_hdr, sizeof g_http_last_hdr, "%s", headers[0]);
    if (strstr(url, "/fail")) return -3;
    const char *resp = "{\"hello\":\"world\",\"n\":[1,2,3]}";
    *out = strdup(resp);
    *out_len = strlen(resp);
    *status = strstr(url, "/404") ? 404 : 200;
    return 0;
}

static char g_last_log[512];
static int  g_log_count;
static void fake_log(const char *id, int level, const char *msg)
{
    (void)level;
    ++g_log_count;
    snprintf(g_last_log, sizeof g_last_log, "[%s] %s", id ? id : "", msg);
}

static char g_last_toast[256];
static int  g_toast_count;
static void fake_toast(const char *title, const char *msg)
{
    ++g_toast_count;
    snprintf(g_last_toast, sizeof g_last_toast, "%s|%s", title, msg);
}

static const evo_plugin_ops_t kOps = {fake_http, fake_log, fake_toast, "0.14.0", NULL};

static const char *kGoodManifest =
    "{\"id\":\"org.evo.hello\",\"name\":\"Hello\",\"version\":\"1.2.3\",\"api\":1,"
    "\"author\":\"EVO\",\"description\":\"Says hello\",\"kinds\":[\"events\"],"
    "\"permissions\":[\"network:api.example.com\",\"network:*.cdn.test\",\"settings\"],"
    "\"min_evo\":\"0.13.0\"}";

static evo_plugin_manifest_t good_manifest(void)
{
    evo_plugin_manifest_t m;
    char err[160];
    evo_plugin_manifest_parse(kGoodManifest, "0.14.0", &m, err, sizeof err);
    return m;
}

static evo_plugin_vm_t *vm_with(const char *code, size_t mem_cap, unsigned long long budget, char *err, int *rc)
{
    evo_plugin_manifest_t m = good_manifest();
    evo_plugin_limits_t lim = {mem_cap, budget};
    evo_plugin_vm_t *vm = evo_plugin_vm_new(&m, "/tmp/evo_test_plugins_req", "/tmp/evo_test_plugin_settings.json", &lim, &kOps);
    if (!vm) return NULL;
    *rc = evo_plugin_vm_load(vm, code, strlen(code), err, 192);
    return vm;
}

/* ---- manifest ---------------------------------------------------------- */

static void t_manifest_good(void)
{
    TEST_START("plugin: manifest with every field");
    evo_plugin_manifest_t m;
    char err[160] = "";
    TEST_ASSERT(evo_plugin_manifest_parse(kGoodManifest, "0.14.0", &m, err, sizeof err) == 0, err);
    TEST_ASSERT(strcmp(m.id, "org.evo.hello") == 0, "id");
    TEST_ASSERT(strcmp(m.name, "Hello") == 0 && strcmp(m.version, "1.2.3") == 0, "name/version");
    TEST_ASSERT(m.api == 1 && strcmp(m.author, "EVO") == 0, "api/author");
    TEST_ASSERT(m.kind_count == 1 && strcmp(m.kinds[0], "events") == 0, "kinds");
    TEST_ASSERT(m.net_host_count == 2 && strcmp(m.net_hosts[1], "*.cdn.test") == 0, "hosts");
    TEST_ASSERT(m.perm_settings == 1 && m.perm_playback == 0, "perms");
    TEST_PASS();
}

static int parse_fails(const char *json, const char *want)
{
    evo_plugin_manifest_t m;
    char err[160] = "";
    if (evo_plugin_manifest_parse(json, "0.14.0", &m, err, sizeof err) == 0) return 0;
    return strstr(err, want) != NULL;
}

static void t_manifest_bad(void)
{
    TEST_START("plugin: manifest missing fields and bad values");
    TEST_ASSERT(parse_fails("[1,2]", "not a JSON object"), "array");
    TEST_ASSERT(parse_fails("{not json", "not a JSON object"), "garbage");
    TEST_ASSERT(parse_fails("{\"name\":\"a\",\"version\":\"1.0.0\",\"api\":1}", "missing field: id"), "id");
    TEST_ASSERT(parse_fails("{\"id\":\"a.b\",\"version\":\"1.0.0\",\"api\":1}", "missing field: name"), "name");
    TEST_ASSERT(parse_fails("{\"id\":\"a.b\",\"name\":\"a\",\"api\":1}", "missing field: version"), "version");
    TEST_ASSERT(parse_fails("{\"id\":\"a.b\",\"name\":\"a\",\"version\":\"1.0.0\"}", "missing field: api"), "api");
    TEST_ASSERT(parse_fails("{\"id\":\"a.b\",\"name\":\"a\",\"version\":\"1.0\",\"api\":1}", "bad version"), "1.0");
    TEST_ASSERT(parse_fails("{\"id\":\"a.b\",\"name\":\"a\",\"version\":\"01.0.0\",\"api\":1}", "bad version"), "01");
    TEST_ASSERT(parse_fails("{\"id\":\"a.b\",\"name\":\"a\",\"version\":\"1.0.0-\",\"api\":1}", "bad version"), "dash");
    TEST_ASSERT(parse_fails("{\"id\":\"a.b\",\"name\":\"a\",\"version\":\"1.0.0\",\"api\":2}", "newer EVO"), "api 2");
    TEST_ASSERT(parse_fails("{\"id\":\"a.b\",\"name\":\"a\",\"version\":\"1.0.0\",\"api\":1.5}", "bad api"), "api 1.5");
    TEST_ASSERT(parse_fails("{\"id\":\"a.b\",\"name\":\"a\",\"version\":\"1.0.0\",\"api\":1,\"min_evo\":\"0.15.0\"}", "needs EVO 0.15.0"), "min_evo");
    TEST_ASSERT(parse_fails("{\"id\":\"a.b\",\"name\":\"a\",\"version\":\"1.0.0\",\"api\":1,\"permissions\":[\"files\"]}", "unknown permission"), "perm");
    TEST_ASSERT(parse_fails("{\"id\":\"a.b\",\"name\":\"a\",\"version\":\"1.0.0\",\"api\":1,\"permissions\":[\"network:a b\"]}", "bad network host"), "host");
    TEST_ASSERT(parse_fails("{\"id\":\"Hello\",\"name\":\"a\",\"version\":\"1.0.0\",\"api\":1}", "bad id"), "upper");
    TEST_ASSERT(parse_fails("{\"id\":\"hello\",\"name\":\"a\",\"version\":\"1.0.0\",\"api\":1}", "bad id"), "no dot");
    TEST_ASSERT(parse_fails("{\"id\":\"org..x\",\"name\":\"a\",\"version\":\"1.0.0\",\"api\":1}", "bad id"), "dots");
    TEST_ASSERT(parse_fails("{\"id\":\"org.x/../y\",\"name\":\"a\",\"version\":\"1.0.0\",\"api\":1}", "bad id"), "slash");
    TEST_PASS();
}

static void t_semver(void)
{
    TEST_START("plugin: semver parse and compare");
    int v[3];
    TEST_ASSERT(evo_semver_parse("1.2.3", v) == 0 && v[0] == 1 && v[1] == 2 && v[2] == 3, "1.2.3");
    TEST_ASSERT(evo_semver_parse("0.0.0-beta.1", v) == 0, "pre");
    TEST_ASSERT(evo_semver_parse("1.2", v) != 0 && evo_semver_parse("a.b.c", v) != 0, "bad");
    TEST_ASSERT(evo_semver_cmp("1.0.0-beta", "1.0.0") < 0, "pre < release");
    TEST_ASSERT(evo_semver_cmp("1.0.0", "1.0.1") < 0 && evo_semver_cmp("1.10.0", "1.9.9") > 0, "order");
    TEST_ASSERT(evo_semver_cmp("2.0.0", "2.0.0") == 0, "equal");
    TEST_ASSERT(evo_semver_cmp("junk", "0.0.1") < 0, "junk lowest");
    TEST_PASS();
}

static void t_url_allowed(void)
{
    TEST_START("plugin: network permission by host");
    evo_plugin_manifest_t m = good_manifest();
    TEST_ASSERT(evo_plugin_url_allowed(&m, "https://api.example.com/v1?q=1"), "exact");
    TEST_ASSERT(evo_plugin_url_allowed(&m, "http://API.Example.com:8080/x"), "case + port");
    TEST_ASSERT(evo_plugin_url_allowed(&m, "https://img.cdn.test/a.png"), "wildcard sub");
    TEST_ASSERT(evo_plugin_url_allowed(&m, "https://cdn.test/"), "wildcard base");
    TEST_ASSERT(!evo_plugin_url_allowed(&m, "https://evilcdn.test/"), "suffix trick");
    TEST_ASSERT(!evo_plugin_url_allowed(&m, "https://example.com/"), "parent");
    TEST_ASSERT(!evo_plugin_url_allowed(&m, "https://api.example.com@evil.com/"), "userinfo");
    TEST_ASSERT(!evo_plugin_url_allowed(&m, "ftp://api.example.com/"), "scheme");
    TEST_ASSERT(!evo_plugin_url_allowed(&m, "https://api.example.com.evil.com/"), "longer host");
    TEST_PASS();
}

/* ---- vm ---------------------------------------------------------------- */

static void t_sandbox(void)
{
    TEST_START("plugin: sandbox has no io/os/package/debug/load");
    char err[192] = "";
    int rc = 0;
    evo_plugin_vm_t *vm = vm_with(
        "function probe()\n"
        "  return io == nil and os == nil and package == nil and debug == nil\n"
        "     and load == nil and loadfile == nil and dofile == nil and string.dump == nil\n"
        "     and type(evo.http.get) == 'function' and evo.api == 1 and evo.version == '0.14.0'\n"
        "     and evo.plugin.id == 'org.evo.hello' and math.floor(2.5) == 2\n"
        "end\n", 0, 0, err, &rc);
    TEST_ASSERT(vm && rc == EVO_PLUGIN_OK, err);
    char *out = NULL;
    rc = evo_plugin_vm_call(vm, "probe", NULL, &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && out && strcmp(out, "true") == 0, out ? out : err);
    free(out);
    rc = evo_plugin_vm_call(vm, "missing", NULL, &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_NOFUNC, "missing function");
    evo_plugin_vm_free(vm);

    /* a syntax error and a runtime error while loading are errors, not kills */
    vm = vm_with("this is not lua", 0, 0, err, &rc);
    TEST_ASSERT(vm && rc == EVO_PLUGIN_ERROR && strstr(err, "main.lua"), "syntax error");
    evo_plugin_vm_free(vm);
    vm = vm_with("io.open('/etc/passwd')", 0, 0, err, &rc);
    TEST_ASSERT(vm && rc == EVO_PLUGIN_ERROR, "io is nil");
    evo_plugin_vm_free(vm);
    TEST_PASS();
}

static void t_instruction_limit(void)
{
    TEST_START("plugin: endless loop is stopped, pcall cannot hide it");
    char err[192] = "";
    int rc = 0;
    evo_plugin_vm_t *vm = vm_with("while true do end", 0, 5000000, err, &rc);
    TEST_ASSERT(vm && rc == EVO_PLUGIN_KILLED && evo_plugin_vm_killed(vm), err);
    TEST_ASSERT(strstr(err, "ran too long") != NULL, err);
    evo_plugin_vm_free(vm);

    vm = vm_with(
        "function spin()\n"
        "  while true do pcall(function() while true do end end) end\n"
        "end\n", 0, 5000000, err, &rc);
    TEST_ASSERT(vm && rc == EVO_PLUGIN_OK, err);
    char *out = NULL;
    rc = evo_plugin_vm_call(vm, "spin", NULL, &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_KILLED, "pcall swallowed the stop");
    rc = evo_plugin_vm_call(vm, "spin", NULL, &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_KILLED, "a killed state must stay dead");
    evo_plugin_vm_free(vm);

    /* the stop also reaches a loop inside a coroutine */
    vm = vm_with("coroutine.wrap(function() while true do end end)()", 0, 5000000, err, &rc);
    TEST_ASSERT(vm && rc == EVO_PLUGIN_KILLED, "coroutine loop");
    evo_plugin_vm_free(vm);
    TEST_PASS();
}

static void t_memory_limit(void)
{
    TEST_START("plugin: memory cap stops the plugin");
    char err[192] = "";
    int rc = 0;
    evo_plugin_vm_t *vm = vm_with("local t = {} for i = 1, 1e9 do t[i] = string.rep('x', 100) .. i end",
                                  2u * 1024u * 1024u, 0, err, &rc);
    TEST_ASSERT(vm && rc == EVO_PLUGIN_KILLED && strstr(err, "memory"), err);
    TEST_ASSERT(evo_plugin_vm_mem_used(vm) <= 2u * 1024u * 1024u, "over the cap");
    evo_plugin_vm_free(vm);

    vm = vm_with("local ok = pcall(string.rep, 'x', 100000000) while true do local s = {} end",
                 2u * 1024u * 1024u, 0, err, &rc);
    TEST_ASSERT(vm && rc == EVO_PLUGIN_KILLED, "pcall around a huge alloc");
    evo_plugin_vm_free(vm);
    TEST_PASS();
}

static void t_http_permission(void)
{
    TEST_START("plugin: http refused for a host not in the manifest");
    char err[192] = "";
    int rc = 0;
    evo_plugin_vm_t *vm = vm_with(
        "function fetch(u)\n"
        "  local r, e = evo.http.get(u, {['X-Test'] = 'yes'})\n"
        "  if not r then return 'ERR ' .. e end\n"
        "  return {ok = r.ok, status = r.status, hello = evo.json.decode(r.body).hello}\n"
        "end\n"
        "function post(u) local r = evo.http.post(u, 'a=1') return r.status end\n"
        "function head(u) local r = evo.http.get(u, nil, {max = 9})\n"
        "  return r.body .. '|' .. tostring(r.truncated) end\n"
        "function whole(u) local r = evo.http.get(u, nil, {max = 4096})\n"
        "  return #r.body .. '|' .. tostring(r.truncated) end\n", 0, 0, err, &rc);
    TEST_ASSERT(vm && rc == EVO_PLUGIN_OK, err);
    g_http_calls = 0;
    char *out = NULL;
    rc = evo_plugin_vm_call(vm, "fetch", "[\"https://evil.com/steal\"]", &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && out && strstr(out, "network permission missing"), out ? out : err);
    TEST_ASSERT(g_http_calls == 0, "refused request reached the network");
    free(out);
    rc = evo_plugin_vm_call(vm, "fetch", "[\"https://api.example.com/x\"]", &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && out, err);
    TEST_ASSERT(strstr(out, "\"hello\":\"world\"") && strstr(out, "\"status\":200") && strstr(out, "\"ok\":true"), out);
    TEST_ASSERT(g_http_calls == 1 && strcmp(g_http_last_hdr, "X-Test: yes") == 0, "header");
    free(out);
    rc = evo_plugin_vm_call(vm, "fetch", "[\"https://api.example.com/fail\"]", &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && out && strstr(out, "request failed"), "failure");
    free(out);
    rc = evo_plugin_vm_call(vm, "post", "[\"https://x.cdn.test/404\"]", &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && out && strcmp(out, "404") == 0, out ? out : err);
    free(out);
    /* {max = n}: the body is cut before it reaches Lua and says so */
    rc = evo_plugin_vm_call(vm, "head", "[\"https://api.example.com/x\"]", &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && out && strcmp(out, "\"{\\\"hello\\\":|true\"") == 0, out ? out : err);
    free(out);
    rc = evo_plugin_vm_call(vm, "whole", "[\"https://api.example.com/x\"]", &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && out && strcmp(out, "\"29|nil\"") == 0, out ? out : err);
    free(out);
    evo_plugin_vm_free(vm);
    TEST_PASS();
}

static void t_json_and_log(void)
{
    TEST_START("plugin: json round trip, log, toast");
    char err[192] = "";
    int rc = 0;
    g_log_count = 0;
    evo_plugin_vm_t *vm = vm_with(
        "print('loaded', 42)\n"
        "function echo(a, b) return {a = a, b = b} end\n"
        "function nul() local t = evo.json.decode('[1,null,3]') return t[2] == evo.json.null end\n"
        "function enc() return evo.json.encode({1, 2, {x = true}}) end\n"
        "function cyc() local t = {} t.t = t return t end\n"
        "function spam() for i = 1, 1000 do evo.log(i) end end\n"
        "function hi() evo.toast('hello there') evo.toast('T', 'M') end\n", 0, 0, err, &rc);
    TEST_ASSERT(vm && rc == EVO_PLUGIN_OK, err);
    TEST_ASSERT(g_log_count == 1 && strstr(g_last_log, "[org.evo.hello] loaded\t42"), g_last_log);
    char *out = NULL;
    rc = evo_plugin_vm_call(vm, "echo", "[{\"k\":[1,2.5,\"s\"]},7]", &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && out, err);
    TEST_ASSERT(strstr(out, "\"k\":[1,2.5,\"s\"]") && strstr(out, "\"b\":7"), out);
    free(out);
    rc = evo_plugin_vm_call(vm, "nul", NULL, &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && strcmp(out, "true") == 0, "json.null");
    free(out);
    rc = evo_plugin_vm_call(vm, "enc", NULL, &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && strcmp(out, "\"[1,2,{\\\"x\\\":true}]\"") == 0, out);
    free(out);
    rc = evo_plugin_vm_call(vm, "cyc", NULL, &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_ERROR && strstr(err, "nested too deep"), "cycle");
    g_log_count = 0;
    rc = evo_plugin_vm_call(vm, "spam", NULL, &out, err, sizeof err);
    free(out);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && g_log_count == 201, "log limit");
    rc = evo_plugin_vm_call(vm, "hi", NULL, &out, err, sizeof err);
    free(out);
    char t[64], msg[192];
    TEST_ASSERT(evo_plugin_vm_take_toast(vm, t, sizeof t, msg, sizeof msg) && strcmp(t, "Hello") == 0
                && strcmp(msg, "hello there") == 0, "toast 1");
    TEST_ASSERT(evo_plugin_vm_take_toast(vm, t, sizeof t, msg, sizeof msg) && strcmp(t, "T") == 0, "toast 2");
    TEST_ASSERT(!evo_plugin_vm_take_toast(vm, t, sizeof t, msg, sizeof msg), "toast queue empty");
    evo_plugin_vm_free(vm);
    TEST_PASS();
}

static void write_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

static void t_settings_and_require(void)
{
    TEST_START("plugin: settings persist, require loads own files");
    remove("/tmp/evo_test_plugin_settings.json");
    mkdir("/tmp/evo_test_plugins_req", 0777);
    write_file("/tmp/evo_test_plugins_req/util.lua", "local M = {} function M.twice(x) return x * 2 end return M\n");
    char err[192] = "";
    int rc = 0;
    evo_plugin_vm_t *vm = vm_with(
        "local util = require('util')\n"
        "function save() return evo.settings.set('lang', 'en') and evo.settings.set('n', 3) end\n"
        "function twice(x) return util.twice(x) end\n"
        "function bad() return require('../etc/passwd') end\n", 0, 0, err, &rc);
    TEST_ASSERT(vm && rc == EVO_PLUGIN_OK, err);
    char *out = NULL;
    rc = evo_plugin_vm_call(vm, "save", NULL, &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && strcmp(out, "true") == 0, err);
    free(out);
    rc = evo_plugin_vm_call(vm, "twice", "[21]", &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && strcmp(out, "42") == 0, "require");
    free(out);
    rc = evo_plugin_vm_call(vm, "bad", NULL, &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_ERROR && strstr(err, "bad module name"), "path escape");
    evo_plugin_vm_free(vm);

    vm = vm_with("function get() return {evo.settings.get('lang'), evo.settings.get('n'), evo.settings.get('x', 'dflt')} end",
                 0, 0, err, &rc);
    rc = evo_plugin_vm_call(vm, "get", NULL, &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && out && strcmp(out, "[\"en\",3,\"dflt\"]") == 0, out ? out : err);
    free(out);
    evo_plugin_vm_free(vm);

    /* no "settings" permission: refused */
    evo_plugin_manifest_t m = good_manifest();
    m.perm_settings = 0;
    vm = evo_plugin_vm_new(&m, NULL, "/tmp/evo_test_plugin_settings.json", NULL, &kOps);
    const char *code = "function get() return evo.settings.get('lang') end";
    evo_plugin_vm_load(vm, code, strlen(code), err, sizeof err);
    rc = evo_plugin_vm_call(vm, "get", NULL, &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_ERROR && strstr(err, "permission"), "settings permission");
    evo_plugin_vm_free(vm);
    TEST_PASS();
}

/* ---- registry ---------------------------------------------------------- */

#define ROOT "/tmp/evo_test_plugins"

static void make_plugin(const char *id, const char *manifest, const char *main_lua)
{
    char path[256];
    snprintf(path, sizeof path, ROOT "/%s", id);
    mkdir(path, 0777);
    snprintf(path, sizeof path, ROOT "/%s/plugin.json", id);
    write_file(path, manifest);
    if (main_lua) {
        snprintf(path, sizeof path, ROOT "/%s/main.lua", id);
        write_file(path, main_lua);
    }
}

static int  g_cb_count, g_cb_ok;
static char g_cb_json[256], g_cb_err[192];
static void on_result(int ok, const char *json, const char *err, void *user)
{
    (void)user;
    ++g_cb_count;
    g_cb_ok = ok;
    snprintf(g_cb_json, sizeof g_cb_json, "%s", json ? json : "");
    snprintf(g_cb_err, sizeof g_cb_err, "%s", err ? err : "");
}

static int state_of(const char *id)
{
    evo_plugin_info_t info;
    for (int i = 0; i < evo_plugins_count(); ++i)
        if (evo_plugins_info(i, &info) == 0 && strcmp(info.id, id) == 0) return info.state;
    return -1;
}

static int wait_for(int (*cond)(void), int ms)
{
    for (int t = 0; t < ms; t += 5) {
        evo_plugins_poll();
        if (cond()) return 1;
        usleep(5000);
    }
    return 0;
}

static int cond_running(void)
{
    return state_of("org.evo.hello") == EVO_PLUGIN_STATE_RUNNING && state_of("org.evo.spin") == EVO_PLUGIN_STATE_RUNNING;
}
static int cond_one_cb(void) { return g_cb_count >= 1; }
static int cond_spin_failed(void) { return state_of("org.evo.spin") == EVO_PLUGIN_STATE_FAILED && g_cb_count >= 1; }
static int cond_builtin_running(void) { return state_of("org.evo.builtin") == EVO_PLUGIN_STATE_RUNNING; }

static void t_registry(void)
{
    TEST_START("plugin: registry loads, calls, stops a bad plugin");
    system("rm -rf " ROOT);
    mkdir(ROOT, 0777);
    make_plugin("org.evo.hello",
                "{\"id\":\"org.evo.hello\",\"name\":\"Hello\",\"version\":\"1.0.0\",\"api\":1,"
                "\"permissions\":[\"network:api.example.com\"]}",
                "evo.log('hi from main')\n"
                "function greet(who) evo.toast('Hello ' .. who) return 'hello ' .. who end\n"
                "function fetch() return evo.http.get('https://api.example.com/x').status end\n");
    make_plugin("org.evo.spin",
                "{\"id\":\"org.evo.spin\",\"name\":\"Spin\",\"version\":\"1.0.0\",\"api\":1}",
                "function spin() while true do end end\n");
    make_plugin("org.evo.wrongname",
                "{\"id\":\"org.evo.other\",\"name\":\"W\",\"version\":\"1.0.0\",\"api\":1}", "");
    make_plugin("org.evo.broken", "{\"id\":\"org.evo.broken\",\"name\":\"B\"}", "");
    mkdir(ROOT "/not-a-plugin", 0777);

    static int added = 0;
    if (!added) {
        evo_plugins_add_builtin("{\"id\":\"org.evo.builtin\",\"name\":\"Built\",\"version\":\"1.0.0\",\"api\":1}",
                                "function ping() return 'pong' end", "../icons/icon_sparkles.png");
        added = 1;
    }
    evo_plugins_set_root_for_test(ROOT, "0.14.0");
    g_toast_count = 0;
    const int n = evo_plugins_init(&kOps);
    TEST_ASSERT(n == 5, "builtin + hello + spin + 2 invalid");
    TEST_ASSERT(state_of("org.evo.hello") >= 0, "hello listed");
    int invalid = 0;
    evo_plugin_info_t info;
    for (int i = 0; i < n; ++i)
        if (evo_plugins_info(i, &info) == 0 && info.state == EVO_PLUGIN_STATE_INVALID) ++invalid;
    TEST_ASSERT(invalid == 2, "wrong folder name and missing fields are invalid");
    TEST_ASSERT(evo_plugins_info(0, &info) == 0 && info.builtin && strcmp(info.icon_path, "../icons/icon_sparkles.png") == 0, "builtin first");

    TEST_ASSERT(wait_for(cond_running, 3000), "plugins did not start");
    TEST_ASSERT(wait_for(cond_builtin_running, 3000), "builtin did not start");

    g_cb_count = 0;
    TEST_ASSERT(evo_plugins_call("org.evo.hello", "greet", "[\"EVO\"]", on_result, NULL) == 0, "queue");
    TEST_ASSERT(wait_for(cond_one_cb, 3000) && g_cb_ok && strcmp(g_cb_json, "\"hello EVO\"") == 0, g_cb_json);
    evo_plugins_poll();
    TEST_ASSERT(g_toast_count == 1 && strcmp(g_last_toast, "Hello|Hello EVO") == 0, g_last_toast);

    g_cb_count = 0;
    evo_plugins_call("org.evo.builtin", "ping", NULL, on_result, NULL);
    TEST_ASSERT(wait_for(cond_one_cb, 3000) && strcmp(g_cb_json, "\"pong\"") == 0, "builtin call");

    /* the endless loop: stopped, the caller is told, the plugin is disabled */
    g_cb_count = 0;
    evo_plugins_call("org.evo.spin", "spin", NULL, on_result, NULL);
    TEST_ASSERT(wait_for(cond_spin_failed, 20000), "spin not stopped");
    TEST_ASSERT(!g_cb_ok && strstr(g_cb_err, "ran too long"), g_cb_err);
    TEST_ASSERT(evo_plugins_call("org.evo.spin", "spin", NULL, on_result, NULL) == -1, "failed plugin takes calls");
    /* and the others keep working */
    TEST_ASSERT(state_of("org.evo.hello") == EVO_PLUGIN_STATE_RUNNING, "hello hurt by spin");

    /* the switch persists */
    TEST_ASSERT(evo_plugins_set_enabled("org.evo.hello", 0) == 0, "switch off");
    TEST_ASSERT(state_of("org.evo.hello") == EVO_PLUGIN_STATE_OFF, "off state");
    TEST_ASSERT(evo_plugins_call("org.evo.hello", "greet", "[\"x\"]", on_result, NULL) == -1, "off plugin takes calls");
    evo_plugins_shutdown();            /* waits for the state.conf saver */
    FILE *f = fopen(ROOT "/state.conf", "rb");
    char buf[512] = "";
    if (f) { buf[fread(buf, 1, sizeof buf - 1, f)] = 0; fclose(f); }
    TEST_ASSERT(strstr(buf, "org.evo.hello=0") != NULL, "state.conf");

    /* a new session keeps it off */
    evo_plugins_init(&kOps);
    TEST_ASSERT(state_of("org.evo.hello") == EVO_PLUGIN_STATE_OFF, "off after restart");
    TEST_ASSERT(evo_plugins_set_enabled("org.evo.hello", 1) == 0, "switch on");
    TEST_ASSERT(wait_for(cond_running, 3000), "restart");
    evo_plugins_shutdown();
    usleep(50000);      /* let detached workers finish before the next suite */
    TEST_PASS();
}

/* ---- #398 scrobbler / events hooks ---- */

static char g_ev_log[4096];
static int  g_ev_count;
static int fake_sink(const char *kind, const char *fn, const char *args)
{
    size_t n = strlen(g_ev_log);
    snprintf(g_ev_log + n, sizeof g_ev_log - n, "%s.%s%s\n", kind, fn,
             strcmp(fn, "on_event") == 0 ? strchr(args, '"') : "");
    ++g_ev_count;
    return 1;
}

static int ev_has(const char *s) { return strstr(g_ev_log, s) != NULL; }

static void t_events_watcher(void)
{
    TEST_START("plugin: playback changes become scrobbler and events calls");
    evo_plugin_events_set_sink_for_test(fake_sink);
    g_ev_log[0] = 0;
    g_ev_count = 0;
    evo_plugin_playback_t pb = {0};
    pb.active = 1;
    pb.duration = 100.0;
    pb.title = "";
    pb.path = "/mnt/usb0/Movie (2020).mkv";
    pb.provider = "";
    pb.item_id = "";

    evo_plugin_events_tick(&pb, 1000);
    TEST_ASSERT(ev_has("scrobbler.on_start\n"), g_ev_log);
    TEST_ASSERT(ev_has("events.on_event\"playback_started\",{\"title\":\"Movie (2020).mkv\",\"file\":\"Movie (2020).mkv\""), g_ev_log);

    pb.position = 5.0;
    evo_plugin_events_tick(&pb, 5000);
    TEST_ASSERT(g_ev_count == 2, "nothing between ticks under 10 s");
    evo_plugin_events_tick(&pb, 11000);
    TEST_ASSERT(ev_has("scrobbler.on_progress\n") && g_ev_count == 3, "progress after 10 s, scrobblers only");

    pb.paused = 1;
    evo_plugin_events_tick(&pb, 12000);
    TEST_ASSERT(ev_has("scrobbler.on_pause\n") && ev_has("\"playback_paused\""), g_ev_log);
    evo_plugin_events_tick(&pb, 40000);
    TEST_ASSERT(!strstr(strstr(g_ev_log, "on_pause"), "on_progress"), "no progress while paused");
    pb.paused = 0;
    evo_plugin_events_tick(&pb, 41000);
    TEST_ASSERT(ev_has("scrobbler.on_resume\n") && ev_has("\"playback_resumed\""), g_ev_log);

    pb.active = 0;
    evo_plugin_events_tick(&pb, 42000);
    TEST_ASSERT(ev_has("scrobbler.on_stop\n") && !ev_has("on_finished"), "early stop is not finished");
    TEST_ASSERT(ev_has("\"playback_stopped\"") && ev_has("\"finished\":false"), g_ev_log);

    /* a new file plays to the end */
    g_ev_log[0] = 0;
    pb.active = 1;
    pb.position = 0.0;
    pb.path = "https://cdn.example.com/show/ep1.mp4";
    pb.title = "Show S01E01";
    evo_plugin_events_tick(&pb, 50000);
    TEST_ASSERT(ev_has("\"title\":\"Show S01E01\",\"file\":\"ep1.mp4\""), g_ev_log);
    pb.position = 99.0;
    pb.eof = 1;
    evo_plugin_events_tick(&pb, 51000);
    TEST_ASSERT(ev_has("scrobbler.on_finished\n") && ev_has("\"playback_finished\""), g_ev_log);
    evo_plugin_events_tick(&pb, 70000);    /* sits on the last frame */
    TEST_ASSERT(!ev_has("on_progress"), "progress after finished");
    pb.active = 0;
    evo_plugin_events_tick(&pb, 52000);
    TEST_ASSERT(ev_has("scrobbler.on_stop\n"), g_ev_log);
    {
        const char *fin = strstr(g_ev_log, "scrobbler.on_finished");
        const char *stop = strstr(g_ev_log, "scrobbler.on_stop");
        TEST_ASSERT(fin && stop && fin < stop && !strstr(fin + 1, "scrobbler.on_finished"), "finished once, before stop");
    }

    /* stopped in the credits counts as finished; a file change stops the old one */
    g_ev_log[0] = 0;
    pb.active = 1; pb.eof = 0; pb.position = 10.0; pb.path = "/a.mkv";
    evo_plugin_events_tick(&pb, 60000);
    pb.position = 97.0;
    evo_plugin_events_tick(&pb, 60100);
    pb.path = "/b.mkv"; pb.position = 0.0;
    evo_plugin_events_tick(&pb, 60200);
    TEST_ASSERT(ev_has("scrobbler.on_finished\nevents.on_event\"playback_finished\""), g_ev_log);
    TEST_ASSERT(ev_has("playback_stopped") && strstr(g_ev_log, "\"file\":\"b.mkv\""), "next file starts");

    g_ev_log[0] = 0;
    evo_plugin_events_app_started("0.14.5");
    TEST_ASSERT(strcmp(g_ev_log, "events.on_event\"app_started\",{\"version\":\"0.14.5\"}]\n") == 0, g_ev_log);
    evo_plugin_events_set_sink_for_test(NULL);
    TEST_PASS();
}

static int cond_scrob_running(void)
{
    return state_of("org.evo.scrob") == EVO_PLUGIN_STATE_RUNNING && state_of("org.evo.plain") == EVO_PLUGIN_STATE_RUNNING;
}

static void t_notify_kinds(void)
{
    TEST_START("plugin: notify reaches only plugins of that kind");
    system("rm -rf " ROOT);
    mkdir(ROOT, 0777);
    make_plugin("org.evo.scrob",
                "{\"id\":\"org.evo.scrob\",\"name\":\"S\",\"version\":\"1.0.0\",\"api\":1,\"kinds\":[\"scrobbler\"]}",
                "n = 0 last = ''\n"
                "function on_start(m) n = n + 1 last = m.title end\n"
                "function count() return n .. ':' .. last end\n");
    make_plugin("org.evo.plain",
                "{\"id\":\"org.evo.plain\",\"name\":\"P\",\"version\":\"1.0.0\",\"api\":1}",
                "n = 0 function on_start() n = n + 1 end function count() return n end\n");
    evo_plugins_set_root_for_test(ROOT, "0.14.0");
    evo_plugins_init(&kOps);
    TEST_ASSERT(wait_for(cond_scrob_running, 3000), "plugins did not start");
    TEST_ASSERT(evo_plugins_has_kind("scrobbler") && !evo_plugins_has_kind("events"), "has_kind");
    TEST_ASSERT(evo_plugins_notify("scrobbler", "on_start", "[{\"title\":\"X\"}]") == 1, "one scrobbler");
    /* a missing hook is not an error: 6 of them must not disable the plugin */
    for (int i = 0; i < 6; ++i) evo_plugins_notify("scrobbler", "on_pause", "[{}]");
    g_cb_count = 0;
    TEST_ASSERT(evo_plugins_call("org.evo.scrob", "count", NULL, on_result, NULL) == 0, "queue");
    TEST_ASSERT(wait_for(cond_one_cb, 3000) && strcmp(g_cb_json, "\"1:X\"") == 0, g_cb_json);
    TEST_ASSERT(state_of("org.evo.scrob") == EVO_PLUGIN_STATE_RUNNING, "missing hooks disabled it");
    g_cb_count = 0;
    TEST_ASSERT(evo_plugins_call("org.evo.plain", "count", NULL, on_result, NULL) == 0, "queue plain");
    TEST_ASSERT(wait_for(cond_one_cb, 3000) && strcmp(g_cb_json, "0") == 0, "a plugin without the kind got it");
    evo_plugins_shutdown();
    usleep(50000);
    TEST_PASS();
}

/* ---- #398 skip kind ------------------------------------------------------ */

static void t_skip_parse(void)
{
    TEST_START("plugin: markers() table -> skip marks");
    evo_plugin_skip_mark_t m[EVO_PLUGIN_SKIP_MAX];
    const char *js =
        "[{\"kind\":\"intro\",\"start\":30,\"stop\":95},"
        "{\"kind\":\"credits\",\"start\":-90},"          /* last 90 s */
        "{\"kind\":\"recap\",\"start\":0,\"end\":20},"    /* recap = intro, `end` also read */
        "{\"kind\":\"outro\",\"start\":1400,\"stop\":9999},"   /* clamped to the duration */
        "{\"kind\":\"preview\",\"start\":5,\"stop\":50},"      /* unknown kind */
        "{\"kind\":\"intro\",\"start\":50,\"stop\":50.5},"     /* too short */
        "{\"kind\":\"intro\"},"                                /* no start */
        "{\"kind\":\"intro\",\"start\":\"10\",\"stop\":40},"   /* start not a number */
        "7, \"x\"]";
    int n = evo_plugin_skip_parse(js, 1500.0, m, EVO_PLUGIN_SKIP_MAX);
    TEST_ASSERT(n == 4, "kept 4");
    TEST_ASSERT(m[0].kind == 1 && m[0].start_sec == 30.0 && m[0].end_sec == 95.0, "intro");
    TEST_ASSERT(m[1].kind == 2 && m[1].start_sec == 1410.0 && m[1].end_sec == 1500.0, "credits from the end");
    TEST_ASSERT(m[2].kind == 1 && m[2].start_sec == 0.0 && m[2].end_sec == 20.0, "recap");
    TEST_ASSERT(m[3].kind == 2 && m[3].end_sec == 1500.0, "clamped");
    /* duration unknown: no stop = to the end; from-the-end marks cannot be placed */
    n = evo_plugin_skip_parse("[{\"kind\":\"credits\",\"start\":600},{\"kind\":\"credits\",\"start\":-60}]", 0.0, m, 4);
    TEST_ASSERT(n == 1 && m[0].start_sec == 600.0 && m[0].end_sec >= 1e8, "to the end, unknown length");
    TEST_ASSERT(evo_plugin_skip_parse("{}", 100.0, m, 4) == 0, "empty Lua table");
    TEST_ASSERT(evo_plugin_skip_parse("null", 100.0, m, 4) == 0, "nil");
    TEST_ASSERT(evo_plugin_skip_parse("not json", 100.0, m, 4) == 0, "junk");
    TEST_ASSERT(evo_plugin_skip_parse(NULL, 100.0, m, 4) == 0, "NULL");
    TEST_ASSERT(evo_plugin_skip_parse(js, 1500.0, m, 2) == 2, "max");
    TEST_PASS();
}

static evo_plugin_result_cb g_sk_cb;
static void *g_sk_user;
static int   g_sk_asks, g_sk_plugins = 1;
static char  g_sk_args[1024];
static int fake_call_kind(const char *kind, const char *fn, const char *args,
                          evo_plugin_result_cb cb, void *user)
{
    if (strcmp(kind, "skip") != 0 || strcmp(fn, "markers") != 0) return 0;
    ++g_sk_asks;
    snprintf(g_sk_args, sizeof g_sk_args, "%s", args ? args : "");
    g_sk_cb = cb;
    g_sk_user = user;
    return g_sk_plugins;
}
static int quiet_sink(const char *k, const char *f, const char *a) { (void)k; (void)f; (void)a; return 1; }

static void t_skip_watcher(void)
{
    TEST_START("plugin: skip plugins asked once per file, answers merged");
    evo_plugin_events_set_sink_for_test(quiet_sink);
    evo_plugin_skip_set_sink_for_test(fake_call_kind);
    g_sk_asks = 0;
    g_sk_plugins = 2;
    evo_plugin_skip_mark_t m[EVO_PLUGIN_SKIP_MAX];
    unsigned gen0 = 0, gen = 0;

    evo_plugin_playback_t pb = {0};
    pb.active = 1;
    pb.title = "Show S01E02";
    pb.path = "evo://jellyfin/abc";
    pb.provider = "jellyfin";
    pb.item_id = "abc";
    evo_plugin_events_tick(&pb, 1000);             /* length not known yet */
    TEST_ASSERT(g_sk_asks == 0, "asked before the duration was known");
    pb.duration = 1500.0;
    evo_plugin_events_tick(&pb, 1100);
    evo_plugin_events_tick(&pb, 1200);
    TEST_ASSERT(g_sk_asks == 1, "one ask per file");
    TEST_ASSERT(strstr(g_sk_args, "[{\"title\":\"Show S01E02\"") == g_sk_args &&
                strstr(g_sk_args, "\"path\":\"evo://jellyfin/abc\"") && strstr(g_sk_args, "\"duration\":1500"),
                g_sk_args);
    TEST_ASSERT(evo_plugin_skip_get(m, EVO_PLUGIN_SKIP_MAX, &gen0) == 0, "no marks before an answer");
    TEST_ASSERT(strcmp(evo_plugin_skip_owner(), "evo://jellyfin/abc") == 0, "owner = the media path");

    /* two plugins answer; one has nothing */
    g_sk_cb(1, "[{\"kind\":\"intro\",\"start\":60,\"stop\":150}]", NULL, g_sk_user);
    TEST_ASSERT(evo_plugin_skip_get(m, EVO_PLUGIN_SKIP_MAX, &gen) == 1 && gen != gen0, "first answer");
    TEST_ASSERT(m[0].kind == 1 && m[0].start_sec == 60.0 && m[0].end_sec == 150.0, "mark");
    gen0 = gen;
    g_sk_cb(0, NULL, "no function markers", g_sk_user);   /* frees the context */
    TEST_ASSERT(evo_plugin_skip_get(m, EVO_PLUGIN_SKIP_MAX, &gen) == 1 && gen == gen0, "an error adds nothing");

    /* the next file: the old marks go, and a late answer for the old file is dropped */
    g_sk_plugins = 1;
    pb.path = "evo://jellyfin/def";
    pb.item_id = "def";
    evo_plugin_events_tick(&pb, 2000);
    TEST_ASSERT(g_sk_asks == 2, "asked for the next file");
    TEST_ASSERT(evo_plugin_skip_get(m, EVO_PLUGIN_SKIP_MAX, &gen) == 0 && gen != gen0, "old marks cleared");
    evo_plugin_result_cb cb2 = g_sk_cb;
    void *u2 = g_sk_user;
    pb.path = "evo://jellyfin/ghi";                 /* moved on before it answered */
    pb.item_id = "ghi";
    evo_plugin_events_tick(&pb, 3000);
    cb2(1, "[{\"kind\":\"credits\",\"start\":-60}]", NULL, u2);
    TEST_ASSERT(evo_plugin_skip_get(m, EVO_PLUGIN_SKIP_MAX, &gen) == 0, "late answer for an old file kept");
    g_sk_cb(1, "[{\"kind\":\"credits\",\"start\":-60}]", NULL, g_sk_user);
    TEST_ASSERT(evo_plugin_skip_get(m, EVO_PLUGIN_SKIP_MAX, &gen) == 1 && m[0].start_sec == 1440.0, "current answer");
    TEST_ASSERT(strcmp(evo_plugin_skip_owner(), "evo://jellyfin/ghi") == 0, "owner follows the file");

    /* live streams are never asked; stopping clears */
    pb.active = 0;
    evo_plugin_events_tick(&pb, 4000);
    TEST_ASSERT(evo_plugin_skip_get(m, EVO_PLUGIN_SKIP_MAX, &gen) == 0, "stop clears");
    pb.active = 1; pb.live = 1; pb.path = "http://tv/x";
    evo_plugin_events_tick(&pb, 5000);
    evo_plugin_events_tick(&pb, 5100);
    TEST_ASSERT(g_sk_asks == 3, "a live stream was asked");

    evo_plugin_skip_set_sink_for_test(NULL);
    evo_plugin_events_set_sink_for_test(NULL);
    g_sk_plugins = 1;
    TEST_PASS();
}

static int cond_skip_running(void) { return state_of("org.evo.skipper") == EVO_PLUGIN_STATE_RUNNING; }
static int cond_skip_marks(void)
{
    evo_plugin_skip_mark_t m[EVO_PLUGIN_SKIP_MAX];
    return evo_plugin_skip_get(m, EVO_PLUGIN_SKIP_MAX, NULL) > 0;
}

static void t_skip_end_to_end(void)
{
    TEST_START("plugin: a Lua skip plugin's markers reach the list");
    system("rm -rf " ROOT);
    mkdir(ROOT, 0777);
    make_plugin("org.evo.skipper",
                "{\"id\":\"org.evo.skipper\",\"name\":\"K\",\"version\":\"1.0.0\",\"api\":1,\"kinds\":[\"skip\"]}",
                "function markers(m)\n"
                "  if m.duration < 60 then return {} end\n"
                "  return { {kind='intro', start=10, stop=40}, {kind='credits', start=m.duration - 30} }\n"
                "end\n");
    evo_plugins_set_root_for_test(ROOT, "0.14.0");
    evo_plugins_init(&kOps);
    TEST_ASSERT(wait_for(cond_skip_running, 3000), "plugin did not start");
    TEST_ASSERT(evo_plugins_has_kind("skip"), "has_kind skip");
    evo_plugin_skip_begin("{\"title\":\"X\",\"duration\":600}", 600.0);
    TEST_ASSERT(wait_for(cond_skip_marks, 3000), "no marks came back");
    evo_plugin_skip_mark_t m[4];
    TEST_ASSERT(evo_plugin_skip_get(m, 4, NULL) == 2, "two marks");
    TEST_ASSERT(m[0].kind == 1 && m[0].start_sec == 10.0 && m[0].end_sec == 40.0, "intro");
    TEST_ASSERT(m[1].kind == 2 && m[1].start_sec == 570.0 && m[1].end_sec == 600.0, "credits");
    evo_plugin_skip_clear();
    evo_plugins_shutdown();
    usleep(50000);
    TEST_PASS();
}

/* ---- #398 subtitles kind ------------------------------------------------- */

static void t_subs_mapping(void)
{
    TEST_START("plugin: subtitles search/download tables");
    char safe[256];
    evo_plugin_safe_path("smb://bob:secret@nas/Movies/A.mkv?x=1", safe, sizeof safe);
    TEST_ASSERT(strcmp(safe, "smb://nas/Movies/A.mkv") == 0, safe);
    evo_plugin_safe_path("/mnt/usb0/A b.mkv", safe, sizeof safe);
    TEST_ASSERT(strcmp(safe, "/mnt/usb0/A b.mkv") == 0, safe);
    evo_plugin_safe_path("https://cdn.x/p/ep1.mp4?token=abc#t", safe, sizeof safe);
    TEST_ASSERT(strcmp(safe, "https://cdn.x/p/ep1.mp4") == 0, safe);

    char *mj = evo_plugin_subs_media_json("The Show", "", 2020, 1, 2, "smb://u:p@nas/TV/The.Show.S01E02.mkv", "8e245d9679d31e12");
    TEST_ASSERT(mj && strstr(mj, "\"title\":\"The Show\"") && strstr(mj, "\"season\":1") &&
                strstr(mj, "\"episode\":2") && strstr(mj, "\"file\":\"The.Show.S01E02.mkv\"") &&
                strstr(mj, "\"path\":\"smb://nas/TV/The.Show.S01E02.mkv\"") && strstr(mj, "\"moviehash\":\"8e245d9679d31e12\"") &&
                !strstr(mj, "u:p"), mj ? mj : "NULL");
    free(mj);

    evo_plugin_sub_cand_t c[8];
    int n = evo_plugin_subs_parse(
        "[{\"label\":\"The.Show.S01E02.WEB\",\"lang\":\"en\",\"id\":42},"
        "{\"name\":\"Other\",\"language\":\"fr\",\"detail\":\"3 downloads\"},"
        "{\"lang\":\"de\"},"                 /* no label: dropped */
        "{\"release\":77,\"url\":\"https://x/s.zip\"}, 5]", c, 8);
    TEST_ASSERT(n == 3, "3 rows");
    TEST_ASSERT(strcmp(c[0].label, "The.Show.S01E02.WEB") == 0 && strcmp(c[0].lang, "en") == 0 &&
                strstr(c[0].cand_json, "\"id\":42"), c[0].cand_json);
    TEST_ASSERT(strcmp(c[1].label, "Other") == 0 && strcmp(c[1].lang, "fr") == 0 &&
                strcmp(c[1].detail, "3 downloads") == 0, c[1].label);
    TEST_ASSERT(strcmp(c[2].label, "77") == 0 && c[2].lang[0] == 0, c[2].label);
    for (int i = 0; i < n; ++i) free(c[i].cand_json);
    TEST_ASSERT(evo_plugin_subs_parse("{}", c, 8) == 0 && evo_plugin_subs_parse("junk", c, 8) == 0, "empty");

    char *text = NULL, url[128];
    size_t len = 0;
    TEST_ASSERT(evo_plugin_subs_download_parse("\"1\\n00:00:01,000 --> 00:00:02,000\\nHi\\n\"", &text, &len, url, sizeof url) == 1 &&
                text && strncmp(text, "1\n00:00:01", 10) == 0 && len == strlen(text), "text");
    free(text);
    TEST_ASSERT(evo_plugin_subs_download_parse("{\"text\":\"WEBVTT\"}", &text, &len, url, sizeof url) == 1 &&
                strcmp(text, "WEBVTT") == 0, "{text}");
    free(text);
    TEST_ASSERT(evo_plugin_subs_download_parse("{\"url\":\"https://dl.example.com/a.zip\"}", &text, &len, url, sizeof url) == 2 &&
                strcmp(url, "https://dl.example.com/a.zip") == 0 && !text, "{url}");
    TEST_ASSERT(evo_plugin_subs_download_parse("{\"url\":\"file:///etc/passwd\"}", &text, &len, url, sizeof url) == 0, "file url refused");
    TEST_ASSERT(evo_plugin_subs_download_parse("null", &text, &len, url, sizeof url) == 0, "nil");
    TEST_ASSERT(evo_plugin_subs_download_parse("\"\"", &text, &len, url, sizeof url) == 0, "empty text");
    TEST_PASS();
}

static volatile int g_wait_done, g_wait_ok, g_wait_late;
static char g_wait_json[256];
static void *waiter(void *arg)
{
    (void)arg;
    char *json = NULL, err[160];
    g_wait_ok = evo_plugins_pending_wait(
        evo_plugins_call_async("org.evo.subs", "search", "[{\"title\":\"Movie\"}]"), 3000, &json, err, sizeof err);
    snprintf(g_wait_json, sizeof g_wait_json, "%s", json ? json : err);
    free(json);
    /* a waiter that gives up first: the late result must not touch freed memory */
    g_wait_late = !evo_plugins_pending_wait(evo_plugins_call_async("org.evo.subs", "search", "[{\"title\":\"Late\"}]"), 0, &json, err, sizeof err) &&
                  strcmp(err, "timed out") == 0;
    g_wait_done = 1;
    return NULL;
}
static int cond_subs_running(void) { return state_of("org.evo.subs") == EVO_PLUGIN_STATE_RUNNING; }
static int cond_wait_done(void) { return g_wait_done; }

static void t_subs_wait_from_worker(void)
{
    TEST_START("plugin: a worker thread waits for a plugin's answer");
    system("rm -rf " ROOT);
    mkdir(ROOT, 0777);
    make_plugin("org.evo.subs",
                "{\"id\":\"org.evo.subs\",\"name\":\"Subs\",\"version\":\"1.0.0\",\"api\":1,\"kinds\":[\"subtitles\"]}",
                "function search(m) return { {label = m.title .. '.WEB', lang = 'en'} } end\n");
    evo_plugins_set_root_for_test(ROOT, "0.14.0");
    evo_plugins_init(&kOps);
    TEST_ASSERT(wait_for(cond_subs_running, 3000), "plugin did not start");
    char ids[4][EVO_PLUGIN_ID_MAX], names[4][64];
    TEST_ASSERT(evo_plugins_list_kind("subtitles", ids, names, 4) == 1 && strcmp(ids[0], "org.evo.subs") == 0 &&
                strcmp(names[0], "Subs") == 0, "list_kind");
    TEST_ASSERT(evo_plugins_list_kind("skip", ids, names, 4) == 0, "list_kind other");
    g_wait_done = 0;
    pthread_t t;
    pthread_create(&t, NULL, waiter, NULL);
    TEST_ASSERT(wait_for(cond_wait_done, 5000), "waiter stuck");
    pthread_join(t, NULL);
    /* a Lua table has no key order: check the parts */
    TEST_ASSERT(g_wait_ok && g_wait_json[0] == '[' && strstr(g_wait_json, "\"label\":\"Movie.WEB\"") &&
                strstr(g_wait_json, "\"lang\":\"en\""), g_wait_json);
    TEST_ASSERT(g_wait_late, "timeout");
    for (int i = 0; i < 100; ++i) { evo_plugins_poll(); usleep(10000); }   /* the late answer lands */
    char *json = NULL, err[64];
    TEST_ASSERT(!evo_plugins_pending_wait(evo_plugins_call_async("org.evo.none", "x", NULL), 10, &json, err, sizeof err) &&
                strcmp(err, "not running") == 0, err);
    evo_plugins_shutdown();
    usleep(50000);
    TEST_PASS();
}

/* ---- #398 source kind ---------------------------------------------------- */

static void t_source_mapping(void)
{
    TEST_START("plugin: source tables -> provider items and streams");
    char pid[32];
    evo_plugin_source_provider_id("org.Example.tv", pid, sizeof pid);
    TEST_ASSERT(strcmp(pid, "org-example-tv") == 0 && evo_provider_id_valid(pid), pid);
    evo_plugin_source_provider_id("org.example.a-very-long-plugin-name.here", pid, sizeof pid);
    TEST_ASSERT(strlen(pid) < EVO_PROVIDER_MAX_ID && evo_provider_id_valid(pid), pid);

    static evo_provider_item_t it[8];
    int more = 0;
    int n = evo_plugin_source_items(
        "{\"items\":[{\"id\":\"f1\",\"title\":\"Films\",\"folder\":true,\"duration\":50},"
        "{\"id\":\"m1\",\"name\":\"Night of the Living Dead\",\"subtitle\":\"1968\",\"plot\":\"Zombies.\","
        "\"poster\":\"https://x/p.jpg\",\"backdrop\":\"file:///etc/x\",\"duration\":5760,\"rating\":7.8},"
        "{\"id\":\"c1\",\"title\":\"News\",\"kind\":\"channel\",\"duration\":99},"
        "{\"title\":\"no id\"},{\"id\":\"x\"},3],\"more\":true}", "root", it, 8, &more);
    TEST_ASSERT(n == 3 && more == 1, "3 rows, more");
    TEST_ASSERT(it[0].is_folder && it[0].kind == EVO_MEDIA_FOLDER && it[0].duration_sec == 0 &&
                strcmp(it[0].parent_id, "root") == 0, "folder");
    TEST_ASSERT(strcmp(it[1].title, "Night of the Living Dead") == 0 && strcmp(it[1].overview, "Zombies.") == 0 &&
                strcmp(it[1].art_url, "https://x/p.jpg") == 0 && it[1].backdrop_url[0] == 0 &&
                it[1].duration_sec == 5760 && strcmp(it[1].rating, "7.8") == 0 && it[1].kind == EVO_MEDIA_VIDEO, "movie");
    TEST_ASSERT(it[2].is_live && it[2].kind == EVO_MEDIA_STREAM && it[2].duration_sec == 0, "channel");
    n = evo_plugin_source_items("[{\"id\":\"a\",\"title\":\"A\"}]", "", it, 8, &more);
    TEST_ASSERT(n == 1 && more == 0, "plain list");
    TEST_ASSERT(evo_plugin_source_items("{}", "", it, 8, &more) == 0 && evo_plugin_source_items("junk", "", it, 8, &more) == 0, "empty");

    static evo_stream_choice_t ch[4];
    n = evo_plugin_source_streams("\"https://cdn/x.m3u8\"", ch, 4);
    TEST_ASSERT(n == 1 && strcmp(ch[0].url, "https://cdn/x.m3u8") == 0 && strcmp(ch[0].label, "Direct") == 0, "string");
    n = evo_plugin_source_streams(
        "[{\"url\":\"https://a/1080.mp4\",\"label\":\"1080p\",\"headers\":{\"Referer\":\"https://a/\",\"X-Bad\":\"1\\r\\nEvil: 1\"},"
        "\"subtitle\":\"https://a/s.srt\",\"height\":1080},"
        "{\"url\":\"rtmp://nope\"},\"ftp://no\",{\"url\":\"http://b/live.ts\",\"live\":true}]", ch, 4);
    TEST_ASSERT(n == 2, "2 streams");
    TEST_ASSERT(strcmp(ch[0].label, "1080p") == 0 && strcmp(ch[0].headers, "Referer: https://a/\r\n") == 0 &&
                strcmp(ch[0].sub_url, "https://a/s.srt") == 0 && ch[0].height == 1080, ch[0].headers);
    TEST_ASSERT(ch[1].is_live && strcmp(ch[1].url, "http://b/live.ts") == 0, "live");
    TEST_ASSERT(evo_plugin_source_streams("null", ch, 4) == 0, "nil");
    TEST_PASS();
}

static int g_src_cb, g_src_ok, g_src_n, g_src_more;
static char g_src_first[192];
static void on_src_items(int ok, const evo_provider_item_t *items, int count, int has_more, void *ud)
{
    (void)ud;
    ++g_src_cb; g_src_ok = ok; g_src_n = count; g_src_more = has_more;
    snprintf(g_src_first, sizeof g_src_first, "%s", count > 0 ? items[0].title : "");
}
static void on_src_streams(int ok, const evo_stream_choice_t *c, int count, void *ud)
{
    (void)ud;
    ++g_src_cb; g_src_ok = ok; g_src_n = count;
    snprintf(g_src_first, sizeof g_src_first, "%s", count > 0 ? c[0].url : "");
}
static int cond_src_running(void) { return state_of("org.evo.tv") == EVO_PLUGIN_STATE_RUNNING; }
static int cond_src_cb(void) { return g_src_cb > 0; }

static void t_source_end_to_end(void)
{
    TEST_START("plugin: a Lua source plugin is a provider");
    system("rm -rf " ROOT);
    mkdir(ROOT, 0777);
    make_plugin("org.evo.tv",
                "{\"id\":\"org.evo.tv\",\"name\":\"Test TV\",\"version\":\"1.0.0\",\"api\":1,\"kinds\":[\"source\"],\"permissions\":[\"network:cdn.example.com\"]}",
                "function list(parent, page)\n"
                "  if parent == '' then return {items = {{id = 'news', title = 'News', folder = true}}, more = false} end\n"
                "  return {{id = parent .. '/1', title = 'Item ' .. page}}\n"
                "end\n"
                "function search(q) return {{id = 's', title = 'Found ' .. q}} end\n"
                "function resolve(id) return {url = 'https://cdn.example.com/' .. id .. '.m3u8', live = true} end\n");
    evo_plugins_set_root_for_test(ROOT, "0.14.0");
    evo_plugins_init(&kOps);
    TEST_ASSERT(wait_for(cond_src_running, 3000), "plugin did not start");
    const int before = evo_provider_count();
    evo_plugin_source_sync();
    const evo_provider_t *p = evo_provider_find("org-evo-tv");
    TEST_ASSERT(p && evo_provider_count() == before + 1 && strcmp(p->name, "Test TV") == 0 &&
                evo_provider_is_enabled("org-evo-tv") && p->is_configured(), "registered");
    evo_plugin_source_sync();
    TEST_ASSERT(evo_provider_count() == before + 1, "registered twice");

    g_src_cb = 0;
    TEST_ASSERT(p->list_catalog("", 0, on_src_items, NULL) == 0, "list queued");
    TEST_ASSERT(wait_for(cond_src_cb, 3000) && g_src_ok && g_src_n == 1 && strcmp(g_src_first, "News") == 0, g_src_first);
    g_src_cb = 0;
    TEST_ASSERT(p->list_catalog("news", 2, on_src_items, NULL) == 0, "list child");
    TEST_ASSERT(wait_for(cond_src_cb, 3000) && g_src_n == 1 && strcmp(g_src_first, "Item 2") == 0, g_src_first);
    g_src_cb = 0;
    TEST_ASSERT(p->search("cats", 0, on_src_items, NULL) == 0, "search");
    TEST_ASSERT(wait_for(cond_src_cb, 3000) && strcmp(g_src_first, "Found cats") == 0, g_src_first);
    g_src_cb = 0;
    TEST_ASSERT(p->resolve("news/1", on_src_streams, NULL) == 0, "resolve");
    TEST_ASSERT(wait_for(cond_src_cb, 3000) && g_src_ok && strcmp(g_src_first, "https://cdn.example.com/news/1.m3u8") == 0, g_src_first);

    /* turned off: it leaves the provider list, and its calls are refused */
    evo_plugins_set_enabled("org.evo.tv", 0);
    evo_plugin_source_sync();
    TEST_ASSERT(!evo_provider_find("org-evo-tv") && evo_provider_count() == before, "still listed");
    TEST_ASSERT(p->list_catalog("", 0, on_src_items, NULL) < 0, "call on a stopped plugin accepted");
    evo_plugins_set_enabled("org.evo.tv", 1);
    TEST_ASSERT(wait_for(cond_src_running, 3000), "restart");
    evo_plugin_source_sync();
    TEST_ASSERT(evo_provider_find("org-evo-tv") == p, "same slot after restart");
    evo_plugins_shutdown();
    evo_plugin_source_sync();
    TEST_ASSERT(!evo_provider_find("org-evo-tv"), "gone after shutdown");
    usleep(50000);
    TEST_PASS();
}

/* ---- #398 playback kind -------------------------------------------------- */

static void t_playback_tables(void)
{
    TEST_START("plugin: playback actions and player commands");
    evo_plugin_action_t a[4];
    int n = evo_plugin_actions_parse(
        "[{\"id\":\"m30\",\"label\":\"Sleep in 30 minutes\"},{\"id\":\"x\"},"
        "{\"id\":7,\"label\":\"Seven\",\"detail\":\"d\"},\"junk\"]", a, 4);
    TEST_ASSERT(n == 2 && strcmp(a[0].id, "m30") == 0 && strcmp(a[0].label, "Sleep in 30 minutes") == 0 &&
                a[0].detail[0] == 0 && strcmp(a[1].id, "7") == 0 && strcmp(a[1].detail, "d") == 0, "actions");
    TEST_ASSERT(evo_plugin_actions_parse("{}", a, 4) == 0 && evo_plugin_actions_parse(NULL, a, 4) == 0, "empty");

    evo_plugin_cmds_t c;
    TEST_ASSERT(evo_plugin_cmds_parse("{\"pause\":true}", &c) == 1 && c.set_pause && c.pause && !c.stop, "pause");
    TEST_ASSERT(evo_plugin_cmds_parse("{\"pause\":false}", &c) == 1 && c.set_pause && !c.pause, "resume");
    TEST_ASSERT(evo_plugin_cmds_parse("{\"stop\":true,\"seek\":-5,\"seek_by\":-30}", &c) == 1 && c.stop &&
                !c.set_seek && c.set_seek_by && c.seek_by == -30.0, "stop, bad seek dropped");
    TEST_ASSERT(evo_plugin_cmds_parse("{\"seek\":120.5,\"next\":true}", &c) == 1 && c.set_seek && c.seek == 120.5 && c.next, "seek next");
    TEST_ASSERT(evo_plugin_cmds_parse("{\"pause\":1,\"stop\":\"yes\"}", &c) == 0, "wrong types do nothing");
    TEST_ASSERT(evo_plugin_cmds_parse("null", &c) == 0 && evo_plugin_cmds_parse("{}", &c) == 0 &&
                evo_plugin_cmds_parse("[]", &c) == 0, "nothing");
    TEST_PASS();
}

/* ---- #400 Marketplace ------------------------------------------------------ */

/* A stored (uncompressed) zip of n files, built here so the test needs no fixtures. */
static unsigned char *make_zip(const char *const *names, const char *const *bodies, int n, size_t *len)
{
    unsigned char *z = (unsigned char *)calloc(1, 64 * 1024);
    size_t p = 0, offs[16];
    #define W16(v) do { z[p++] = (unsigned char)((v) & 0xff); z[p++] = (unsigned char)(((v) >> 8) & 0xff); } while (0)
    #define W32(v) do { W16((v) & 0xffff); W16(((v) >> 16) & 0xffff); } while (0)
    for (int i = 0; i < n; ++i) {
        const unsigned nl = (unsigned)strlen(names[i]), bl = (unsigned)strlen(bodies[i]);
        const unsigned long crc = crc32(0L, (const unsigned char *)bodies[i], bl);
        offs[i] = p;
        W32(0x04034b50u); W16(20); W16(0); W16(0); W16(0); W16(0); W32(crc); W32(bl); W32(bl); W16(nl); W16(0);
        memcpy(z + p, names[i], nl); p += nl;
        memcpy(z + p, bodies[i], bl); p += bl;
    }
    const size_t cd = p;
    for (int i = 0; i < n; ++i) {
        const unsigned nl = (unsigned)strlen(names[i]), bl = (unsigned)strlen(bodies[i]);
        const unsigned long crc = crc32(0L, (const unsigned char *)bodies[i], bl);
        W32(0x02014b50u); W16(20); W16(20); W16(0); W16(0); W16(0); W16(0); W32(crc); W32(bl); W32(bl);
        W16(nl); W16(0); W16(0); W16(0); W16(0); W32(0); W32((unsigned)offs[i]);
        memcpy(z + p, names[i], nl); p += nl;
    }
    const size_t cds = p - cd;
    W32(0x06054b50u); W16(0); W16(0); W16(n); W16(n); W32((unsigned)cds); W32((unsigned)cd); W16(0);
    #undef W16
    #undef W32
    *len = p;
    return z;
}

static int file_has(const char *path, const char *text)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    char buf[512] = {0};
    fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    return strstr(buf, text) != NULL;
}

static void t_market_index(void)
{
    TEST_START("market: index.json parsing and versions");
    static evo_market_entry_t e[8];
    const char *sha = "b3dc7e1103c720238f7d17ecf0f4cf65edeef968f289943100f21a0e34aba208";
    char js[4096];
    snprintf(js, sizeof js,
        "{\"format\":1,\"plugins\":["
        "{\"id\":\"org.a.one\",\"name\":\"One\",\"version\":\"1.2.0\",\"api\":1,\"kinds\":[\"source\",\"skip\"],"
        "\"permissions\":[\"network:x.com\"],\"zip\":\"https://h/one.zip\",\"sha256\":\"%s\",\"size\":99,\"icon\":\"https://h/i.png\"},"
        "{\"id\":\"org.a.bad\",\"name\":\"Bad\",\"version\":\"one\",\"api\":1,\"zip\":\"https://h/b.zip\",\"sha256\":\"%s\"},"
        "{\"id\":\"org.a.nozip\",\"name\":\"NoZip\",\"version\":\"1.0.0\",\"api\":1,\"sha256\":\"%s\"},"
        "{\"id\":\"org.a.badsha\",\"name\":\"X\",\"version\":\"1.0.0\",\"api\":1,\"zip\":\"https://h/x.zip\",\"sha256\":\"ABC\"},"
        "7]}", sha, sha, sha);
    TEST_ASSERT(evo_market_parse_index(js, e, 8) == 1, "one good entry");
    TEST_ASSERT(strcmp(e[0].id, "org.a.one") == 0 && strcmp(e[0].kinds, "source, skip") == 0 &&
                strcmp(e[0].permissions, "network:x.com") == 0 && e[0].size == 99, e[0].kinds);
    TEST_ASSERT(evo_market_parse_index("[]", e, 8) == -1 && evo_market_parse_index("junk", e, 8) == -1 &&
                evo_market_parse_index("{\"plugins\":[]}", e, 8) == 0, "junk");
    TEST_ASSERT(evo_market_version_cmp("1.10.0", "1.9.3") > 0 && evo_market_version_cmp("1.0.0", "1.0.0") == 0, "cmp");
    char sum[65];
    evo_market_sha256("abc", 3, sum);
    TEST_ASSERT(strcmp(sum, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0, sum);
    TEST_PASS();
}

static int cond_mk_running(void) { return state_of("org.evo.mk") == EVO_PLUGIN_STATE_RUNNING; }

static void t_market_install(void)
{
    TEST_START("market: install, refuse bad zips, update, remove");
    system("rm -rf " ROOT);
    mkdir(ROOT, 0777);
    evo_plugins_set_root_for_test(ROOT, "0.14.0");
    evo_plugins_init(&kOps);
    const int before = evo_plugins_count();

    const char *names[] = {"plugin.json", "main.lua", "lib/util.lua"};
    const char *v1[] = {"{\"id\":\"org.evo.mk\",\"name\":\"Mk\",\"version\":\"1.0.0\",\"api\":1,\"permissions\":[\"settings\"]}",
                        "function hi() return 'v1' end evo.settings.set('k', 'kept')\n", "-- util\n"};
    size_t len = 0;
    unsigned char *zip = make_zip(names, v1, 3, &len);
    evo_market_entry_t e;
    memset(&e, 0, sizeof e);
    snprintf(e.id, sizeof e.id, "org.evo.mk");
    snprintf(e.version, sizeof e.version, "1.0.0");
    evo_market_sha256(zip, len, e.sha256);
    char err[160] = {0};

    /* a damaged download is refused and leaves nothing */
    char good[65];
    snprintf(good, sizeof good, "%s", e.sha256);
    e.sha256[0] = e.sha256[0] == 'a' ? 'b' : 'a';
    TEST_ASSERT(evo_market_install(&e, zip, len, ROOT, "0.14.0", err, sizeof err) != 0 && strstr(err, "checksum"), err);
    struct stat st;
    TEST_ASSERT(stat(ROOT "/org.evo.mk", &st) != 0 && stat(ROOT "/.tmp-org.evo.mk", &st) != 0, "left behind");
    snprintf(e.sha256, sizeof e.sha256, "%s", good);

    TEST_ASSERT(evo_market_install(&e, zip, len, ROOT, "0.14.0", err, sizeof err) == 0, err);
    TEST_ASSERT(file_has(ROOT "/org.evo.mk/main.lua", "v1") && file_has(ROOT "/org.evo.mk/lib/util.lua", "util") &&
                stat(ROOT "/.tmp-org.evo.mk", &st) != 0, "files");
    TEST_ASSERT(evo_plugins_reload("org.evo.mk", err, sizeof err) == 0 && evo_plugins_count() == before + 1, err);
    TEST_ASSERT(wait_for(cond_mk_running, 3000), "did not start after install");
    g_cb_count = 0;
    evo_plugins_call("org.evo.mk", "hi", NULL, on_result, NULL);
    TEST_ASSERT(wait_for(cond_one_cb, 3000) && strcmp(g_cb_json, "\"v1\"") == 0, g_cb_json);

    /* a zip whose manifest does not load: refused, the installed version stays */
    const char *broken[] = {"plugin.json", "main.lua"};
    const char *bb[] = {"{\"id\":\"org.evo.mk\",\"name\":\"Mk\",\"version\":\"2.0.0\",\"api\":99}", "x()"};
    size_t blen = 0;
    unsigned char *bz = make_zip(broken, bb, 2, &blen);
    evo_market_entry_t e2 = e;
    snprintf(e2.version, sizeof e2.version, "2.0.0");
    evo_market_sha256(bz, blen, e2.sha256);
    TEST_ASSERT(evo_market_install(&e2, bz, blen, ROOT, "0.14.0", err, sizeof err) != 0 && strstr(err, "plugin.json"), err);
    TEST_ASSERT(file_has(ROOT "/org.evo.mk/main.lua", "v1") && stat(ROOT "/.tmp-org.evo.mk", &st) != 0, "old version damaged");
    free(bz);

    /* unsafe paths are refused */
    const char *evil[] = {"plugin.json", "../evil.lua"};
    const char *eb[] = {v1[0], "x"};
    bz = make_zip(evil, eb, 2, &blen);
    evo_market_sha256(bz, blen, e.sha256);
    TEST_ASSERT(evo_market_install(&e, bz, blen, ROOT, "0.14.0", err, sizeof err) != 0 && strstr(err, "unsafe"), err);
    TEST_ASSERT(stat(ROOT "/../evil.lua", &st) != 0, "wrote outside");
    free(bz);

    /* an update replaces the code and keeps what the plugin stored */
    TEST_ASSERT(file_has(ROOT "/org.evo.mk/settings.json", "kept"), "settings not written");
    const char *v2[] = {"{\"id\":\"org.evo.mk\",\"name\":\"Mk\",\"version\":\"1.1.0\",\"api\":1,\"permissions\":[\"settings\"]}",
                        "function hi() return 'v2:' .. tostring(evo.settings.get('k')) end\n"};
    bz = make_zip(names, v2, 2, &blen);
    evo_market_entry_t e3 = e;
    snprintf(e3.version, sizeof e3.version, "1.1.0");
    evo_market_sha256(bz, blen, e3.sha256);
    TEST_ASSERT(evo_market_install(&e3, bz, blen, ROOT, "0.14.0", err, sizeof err) == 0, err);
    TEST_ASSERT(evo_plugins_reload("org.evo.mk", err, sizeof err) == 0 && evo_plugins_count() == before + 1, "reload twice counted twice");
    TEST_ASSERT(wait_for(cond_mk_running, 3000), "did not restart after update");
    g_cb_count = 0;
    evo_plugins_call("org.evo.mk", "hi", NULL, on_result, NULL);
    TEST_ASSERT(wait_for(cond_one_cb, 3000) && strcmp(g_cb_json, "\"v2:kept\"") == 0, g_cb_json);
    TEST_ASSERT(stat(ROOT "/org.evo.mk/lib/util.lua", &st) != 0, "old files stayed");
    free(bz);

    /* remove */
    TEST_ASSERT(evo_plugins_forget("org.evo.mk") == 0 && evo_market_remove(ROOT, "org.evo.mk") == 0, "remove");
    TEST_ASSERT(stat(ROOT "/org.evo.mk", &st) != 0 && evo_plugins_count() == before, "still there");
    TEST_ASSERT(evo_plugins_call("org.evo.mk", "hi", NULL, on_result, NULL) != 0, "removed plugin took a call");
    TEST_ASSERT(evo_market_remove(ROOT, "../x") != 0, "remove outside");
    /* and it can come back */
    snprintf(e.sha256, sizeof e.sha256, "%s", good);
    TEST_ASSERT(evo_market_install(&e, zip, len, ROOT, "0.14.0", err, sizeof err) == 0 &&
                evo_plugins_reload("org.evo.mk", err, sizeof err) == 0 && evo_plugins_count() == before + 1, err);
    free(zip);
    evo_plugins_shutdown();
    usleep(50000);
    TEST_PASS();
}

/* ---- #398 metadata kind ---------------------------------------------------- */

static evo_plugin_result_cb g_mt_cb;
static void *g_mt_user;
static int g_mt_asks;
static char g_mt_args[1024];
static int fake_meta_call(const char *kind, const char *fn, const char *args, evo_plugin_result_cb cb, void *user)
{
    if (strcmp(kind, "metadata") != 0 || strcmp(fn, "lookup") != 0) return 0;
    ++g_mt_asks;
    snprintf(g_mt_args, sizeof g_mt_args, "%s", args ? args : "");
    g_mt_cb = cb;
    g_mt_user = user;
    return 1;
}
static char g_mt_last[1024];
static int meta_sink(const char *k, const char *f, const char *a)
{
    if (strcmp(k, "scrobbler") == 0) snprintf(g_mt_last, sizeof g_mt_last, "%s:%s", f, a);
    return 1;
}

static void t_metadata(void)
{
    TEST_START("plugin: metadata lookup, merged into the media table");
    evo_plugin_meta_t m;
    TEST_ASSERT(evo_plugin_meta_parse("{\"title\":\"The Fellowship\",\"year\":\"2001\",\"imdb\":\"tt0120737\","
                                      "\"poster\":\"file:///x\",\"season\":-1}", &m) == 1 &&
                strcmp(m.title, "The Fellowship") == 0 && m.year == 2001 && m.season == 0 && m.poster[0] == 0 &&
                strcmp(m.imdb, "tt0120737") == 0, "parse");
    TEST_ASSERT(evo_plugin_meta_parse("{\"year\":1999}", &m) == 0 && evo_plugin_meta_parse("[]", &m) == 0 &&
                evo_plugin_meta_parse(NULL, &m) == 0, "nothing to show");

    evo_plugin_events_set_sink_for_test(meta_sink);
    evo_plugin_meta_set_sink_for_test(fake_meta_call);
    evo_plugin_skip_set_sink_for_test(fake_call_kind);   /* keep skip asks away from the registry */
    g_mt_asks = 0;
    evo_plugin_playback_t pb = {0};
    pb.active = 1;
    pb.duration = 1400;
    pb.title = "Show S01E02";
    pb.path = "/mnt/usb0/Show.S01E02.mkv";
    pb.provider = "";
    pb.item_id = "";
    g_mt_last[0] = 0;
    evo_plugin_events_tick(&pb, 1000);
    TEST_ASSERT(g_mt_asks == 1 && strstr(g_mt_args, "\"file\":\"Show.S01E02.mkv\""), g_mt_args);
    TEST_ASSERT(g_mt_last[0] == 0, "on_start did not wait for the metadata answer");
    g_mt_cb(1, "{\"show\":\"The Show\",\"title\":\"Pilot\",\"season\":1,\"episode\":2,\"year\":2020}", NULL, g_mt_user);
    unsigned gen = 0;
    TEST_ASSERT(evo_plugin_meta_get(&m, &gen) == 1 && strcmp(m.show, "The Show") == 0 && m.episode == 2, "stored");
    evo_plugin_events_tick(&pb, 1500);                 /* the answer is in: on_start goes, with it */
    TEST_ASSERT(strstr(g_mt_last, "on_start:") && strstr(g_mt_last, "\"show\":\"The Show\""), g_mt_last);
    pb.paused = 1;
    evo_plugin_events_tick(&pb, 2000);
    TEST_ASSERT(strstr(g_mt_last, "on_pause:") && strstr(g_mt_last, "\"title\":\"Pilot\"") &&
                strstr(g_mt_last, "\"show\":\"The Show\"") && strstr(g_mt_last, "\"season\":1") &&
                strstr(g_mt_last, "\"episode\":2"), g_mt_last);

    /* the next file: the old answer is gone before anyone hears of it */
    pb.paused = 0;
    pb.path = "/mnt/usb0/Other.mkv";
    pb.title = "";
    evo_plugin_events_tick(&pb, 3000);
    TEST_ASSERT(evo_plugin_meta_get(&m, NULL) == 0 && g_mt_asks == 2, "cleared");
    TEST_ASSERT(strstr(g_mt_last, "on_stop:"), "old file not stopped first");
    evo_plugin_events_tick(&pb, 4000);                 /* no answer yet: still held */
    TEST_ASSERT(!strstr(g_mt_last, "on_start:"), g_mt_last);
    evo_plugin_events_tick(&pb, 6100);                 /* 3 s without an answer: it goes anyway */
    TEST_ASSERT(strstr(g_mt_last, "on_start:") && strstr(g_mt_last, "\"title\":\"Other.mkv\"") &&
                !strstr(g_mt_last, "The Show"), g_mt_last);

    /* media-server items are never looked up */
    pb.active = 0;
    evo_plugin_events_tick(&pb, 7000);
    pb.active = 1; pb.path = "evo://jellyfin/x"; pb.provider = "jellyfin"; pb.item_id = "x";
    evo_plugin_events_tick(&pb, 8000);
    TEST_ASSERT(g_mt_asks == 2, "a server item was looked up");

    evo_plugin_meta_set_sink_for_test(NULL);
    evo_plugin_skip_set_sink_for_test(NULL);
    evo_plugin_events_set_sink_for_test(NULL);
    TEST_PASS();
}

/* ---- #402 audio DSP and the audio kind ---- */

/* sine of `hz` at amplitude amp (0..1) on channel ch of an interleaved block */
static void sine(int16_t *b, int frames, int chans, int ch, float hz, float amp)
{
    for (int f = 0; f < frames; ++f)
        b[f * chans + ch] = (int16_t)(amp * 32767.0f * sinf(2.0f * 3.14159265f * hz * (float)f / 48000.0f));
}
static int peak_of(const int16_t *b, int frames, int chans, int ch, int from)
{
    int p = 0;
    for (int f = from; f < frames; ++f) { int a = b[f * chans + ch]; if (a < 0) a = -a; if (a > p) p = a; }
    return p;
}

static void t_audio_dsp(void)
{
    TEST_START("audio: DSP bypass, dialogue, EQ, night mode, limiter");
    enum { N = 9600 };
    static int16_t a[N * 8], b[N * 8];
    evo_audio_dsp_set(NULL);
    evo_audio_dsp_reset();
    for (int i = 0; i < N * 8; ++i) a[i] = (int16_t)((i * 7919) % 60000 - 30000);
    memcpy(b, a, sizeof a);
    evo_audio_dsp_process(b, N, 8, 48000);
    TEST_ASSERT(memcmp(a, b, sizeof a) == 0 && !evo_audio_dsp_active(), "off = bit-identical");
    evo_audio_dsp_params_t z = {0, 0, 0, 0, 0};
    evo_audio_dsp_set(&z);
    memcpy(b, a, sizeof a);
    evo_audio_dsp_process(b, N, 8, 48000);
    TEST_ASSERT(memcmp(a, b, sizeof a) == 0, "all-neutral = bit-identical");

    /* dialogue +6 dB on 7.1: the centre doubles, the fronts stay */
    memset(a, 0, sizeof a);
    sine(a, N, 8, 0, 440, 0.1f);
    sine(a, N, 8, 2, 440, 0.1f);
    evo_audio_dsp_params_t d = {0, 6.0f, 0, 0, 0};
    evo_audio_dsp_set(&d);
    TEST_ASSERT(evo_audio_dsp_active(), "active");
    evo_audio_dsp_process(a, N, 8, 48000);
    const int pc = peak_of(a, N, 8, 2, 0), pl = peak_of(a, N, 8, 0, 0);
    TEST_ASSERT(pc > 6200 && pc < 6800 && pl > 3200 && pl < 3350, "centre +6 dB, left unchanged");

    /* stereo dialogue: speech band up, 60 Hz hum nearly unchanged */
    evo_audio_dsp_reset();
    static int16_t s[N * 2], h[N * 2];
    memset(s, 0, sizeof s); memset(h, 0, sizeof h);
    sine(s, N, 2, 0, 1500, 0.1f); sine(s, N, 2, 1, 1500, 0.1f);
    sine(h, N, 2, 0, 60, 0.1f);   sine(h, N, 2, 1, 60, 0.1f);
    evo_audio_dsp_process(s, N, 2, 48000);
    evo_audio_dsp_reset();
    evo_audio_dsp_process(h, N, 2, 48000);
    TEST_ASSERT(peak_of(s, N, 2, 0, N / 2) > 5500 && peak_of(h, N, 2, 0, N / 2) < 3700, "speech band lifted, hum not");

    /* EQ bass +6: 50 Hz up ~2x, 5 kHz unchanged */
    evo_audio_dsp_params_t e = {0, 0, 6.0f, 0, 0};
    evo_audio_dsp_set(&e);
    evo_audio_dsp_reset();
    memset(s, 0, sizeof s); memset(h, 0, sizeof h);
    sine(s, N, 2, 0, 50, 0.1f);
    sine(h, N, 2, 0, 5000, 0.1f);
    evo_audio_dsp_process(s, N, 2, 48000);
    evo_audio_dsp_reset();
    evo_audio_dsp_process(h, N, 2, 48000);
    TEST_ASSERT(peak_of(s, N, 2, 0, N / 2) > 5600 && peak_of(h, N, 2, 0, N / 2) < 3500, "bass shelf");

    /* night mode: a loud passage is pulled down more than a quiet one */
    evo_audio_dsp_params_t nm = {100, 0, 0, 0, 0};
    evo_audio_dsp_set(&nm);
    evo_audio_dsp_reset();
    memset(s, 0, sizeof s); memset(h, 0, sizeof h);
    sine(s, N, 2, 0, 440, 0.9f);    /* loud */
    sine(h, N, 2, 0, 440, 0.02f);   /* quiet */
    evo_audio_dsp_process(s, N, 2, 48000);
    evo_audio_dsp_reset();
    evo_audio_dsp_process(h, N, 2, 48000);
    const double loud = peak_of(s, N, 2, 0, N / 2) / (0.9 * 32767.0), quiet = peak_of(h, N, 2, 0, N / 2) / (0.02 * 32767.0);
    TEST_ASSERT(loud < 0.5 && quiet > 1.5, "compressed: loud down, quiet up (makeup)");

    /* a full-scale signal plus +12 dB never wraps */
    evo_audio_dsp_params_t hot = {0, 12.0f, 12.0f, 12.0f, 12.0f};
    evo_audio_dsp_set(&hot);
    evo_audio_dsp_reset();
    for (int i = 0; i < N * 2; ++i) s[i] = (i & 1) ? 32767 : -32768;
    evo_audio_dsp_process(s, N, 2, 48000);
    int wrapped = 0;
    for (int i = 2; i < N * 2; i += 2) wrapped |= (s[i] > 0);   /* left stays negative */
    TEST_ASSERT(!wrapped, "no wraparound");
    evo_audio_dsp_params_t big = {500, 40.0f, -40.0f, 0, 99.0f}, got;
    evo_audio_dsp_set(&big);
    evo_audio_dsp_get(&got);
    TEST_ASSERT(got.night == 100 && got.dialogue_db == 12.0f && got.bass_db == -12.0f && got.treble_db == 12.0f, "clamped");
    evo_audio_dsp_set(NULL);
    TEST_PASS();
}

static int cond_audio_up(void) { return state_of("org.x.snd") == EVO_PLUGIN_STATE_RUNNING; }

static void t_audio_kind(void)
{
    TEST_START("audio: presets parse, pick, restore, plugin off");
    evo_plugin_audio_preset_t p[8];
    int n = evo_plugin_audio_parse("[{\"id\":\"n\",\"label\":\"Night\",\"night\":70,\"dialogue\":4},"
                                   "{\"label\":\"no id\"},{\"id\":\"b\",\"label\":\"Bass\",\"bass\":6,\"detail\":\"d\"},5]", p, 8);
    TEST_ASSERT(n == 2 && p[0].night == 70 && p[0].dialogue_db == 4.0f && p[1].bass_db == 6.0f &&
                strcmp(p[1].detail, "d") == 0, "parse");
    TEST_ASSERT(evo_plugin_audio_parse("nope", p, 8) == 0 && evo_plugin_audio_parse("{}", p, 8) == 0, "junk");

    system("rm -rf " ROOT);
    mkdir(ROOT, 0777);
    make_plugin("org.x.snd", "{\"id\":\"org.x.snd\",\"name\":\"Snd\",\"version\":\"1.0.0\",\"api\":1,\"kinds\":[\"audio\"]}",
                "function presets(m) return {{id='v', label='Voices', dialogue=8}} end");
    evo_plugin_audio_reset_for_test();
    evo_plugins_set_root_for_test(ROOT, "0.14.5");
    evo_plugins_init(&kOps);
    TEST_ASSERT(wait_for(cond_audio_up, 3000), "running");
    evo_plugin_audio_tick();
    TEST_ASSERT(!evo_audio_dsp_active(), "nothing picked: off");

    evo_plugin_audio_preset_t v = {"v", "Voices", "", 0, 8.0f, 0, 0, 0};
    evo_plugin_audio_choose("org.x.snd", &v);
    char pl[96], ps[64];
    TEST_ASSERT(evo_audio_dsp_active() && evo_plugin_audio_current(pl, sizeof pl, ps, sizeof ps) &&
                strcmp(pl, "org.x.snd") == 0 && strcmp(ps, "v") == 0, "picked");
    FILE *f = fopen(ROOT "/.audio", "rb");
    TEST_ASSERT(f != NULL, ".audio saved");
    if (f) fclose(f);

    /* a new session: the pick is applied again once the plugin runs */
    evo_plugins_shutdown();
    evo_plugin_audio_reset_for_test();
    evo_plugins_init(&kOps);
    TEST_ASSERT(wait_for(cond_audio_up, 3000), "running again");
    for (int t = 0; t < 600 && !evo_audio_dsp_active(); ++t) { evo_plugin_audio_tick(); evo_plugins_poll(); usleep(5000); }
    evo_audio_dsp_params_t cur;
    evo_audio_dsp_get(&cur);
    TEST_ASSERT(evo_audio_dsp_active() && cur.dialogue_db == 8.0f, "restored from presets()");

    /* switched off: the effect goes */
    TEST_ASSERT(evo_plugins_set_enabled("org.x.snd", 0) == 0, "off");
    evo_plugin_audio_tick();
    TEST_ASSERT(!evo_audio_dsp_active(), "effect gone with the plugin");
    evo_plugins_set_enabled("org.x.snd", 1);
    evo_plugin_audio_choose(NULL, NULL);
    TEST_ASSERT(!evo_audio_dsp_active() && !evo_plugin_audio_current(NULL, 0, NULL, 0), "effects off");
    f = fopen(ROOT "/.audio", "rb");
    TEST_ASSERT(f == NULL, ".audio removed");
    evo_plugins_shutdown();
    usleep(50000);
    evo_plugin_audio_reset_for_test();
    TEST_PASS();
}

/* ---- #399 theme plugins ---- */

static int cond_nomain_failed(void) { return state_of("org.x.nomain") == EVO_PLUGIN_STATE_FAILED; }

static int cond_themes_up(void)
{
    return state_of("org.evo.theme.ember") == EVO_PLUGIN_STATE_RUNNING &&
           state_of("org.x.lit") == EVO_PLUGIN_STATE_RUNNING;
}

static void t_themes(void)
{
    TEST_START("plugin: theme plugins fill the theme list, live");
    system("rm -rf " ROOT);
    mkdir(ROOT, 0777);
    /* the real built-in Ember, as an installed copy */
    char root[600], cmd[1400];
    snprintf(root, sizeof root, "%s", __FILE__);
    char *cut = strstr(root, "/tests/test_cov_plugin.c");
    TEST_ASSERT(cut, "repo root");
    *cut = 0;
    snprintf(cmd, sizeof cmd, "cp -r '%s/projects/evoplayer/assets/plugins/org.evo.theme.ember' " ROOT "/", root);
    TEST_ASSERT(system(cmd) == 0, "copy ember");
    /* a theme with Lua and its own icon; a broken one; a non-theme without main.lua */
    make_plugin("org.x.lit", "{\"id\":\"org.x.lit\",\"name\":\"Lit\",\"version\":\"1.0.0\",\"api\":1,\"kinds\":[\"theme\"]}",
                "function theme(ctx) if ctx.hour ~= nil then return {accent = '#FF0000', name = 'HIJACK'} end end");
    write_file(ROOT "/org.x.lit/theme.json", "{\"accent\":\"#00FF00\",\"radius\":20}");
    mkdir(ROOT "/org.x.lit/icons", 0777);
    write_file(ROOT "/org.x.lit/icons/icon_home.png", "PNGDATA");
    make_plugin("org.x.broken", "{\"id\":\"org.x.broken\",\"name\":\"Broken\",\"version\":\"1.0.0\",\"api\":1,\"kinds\":[\"theme\"]}", NULL);
    write_file(ROOT "/org.x.broken/theme.json", "not json");
    make_plugin("org.x.nomain", "{\"id\":\"org.x.nomain\",\"name\":\"NoMain\",\"version\":\"1.0.0\",\"api\":1,\"kinds\":[\"events\"]}", NULL);

    evo_theme_reset();
    evo_plugins_set_root_for_test(ROOT, "0.14.5");
    evo_plugins_init(&kOps);
    TEST_ASSERT(wait_for(cond_themes_up, 3000), "themes running");
    TEST_ASSERT(state_of("org.x.broken") == EVO_PLUGIN_STATE_RUNNING, "a data-only theme runs with no worker");
    TEST_ASSERT(wait_for(cond_nomain_failed, 3000), "a non-theme without main.lua fails");
    char *buf = NULL;
    size_t len = 0;
    TEST_ASSERT(evo_plugins_read_file("org.x.lit", "theme.json", &buf, &len, 4096) == 0 && len > 10, "read_file");
    free(buf);
    TEST_ASSERT(evo_plugins_read_file("org.x.lit", "../org.x.broken/theme.json", &buf, &len, 4096) != 0 &&
                evo_plugins_read_file("org.x.lit", "/etc/passwd", &buf, &len, 4096) != 0, "no way out of the folder");

    evo_plugin_theme_tick(1000);
    TEST_ASSERT(evo_theme_count() == 3, "MIDNIGHT, EMBER, LIT; the broken one left out");
    TEST_ASSERT(evo_theme_set_by_name("EMBER") == 1 && evo_theme_current()->accent == EVO_RGBA(0xFF, 0xA5, 0x28, 255) &&
                evo_theme_current()->radius == 14, "Ember's values");
    TEST_ASSERT(!evo_plugin_theme_asset("icons/icon_home.png", &buf, &len), "Ember replaces no icon");

    /* the Lua theme: theme.json first, then theme(ctx) recolours it (the name stays) */
    TEST_ASSERT(evo_theme_set_by_name("LIT") == 2 && evo_theme_current()->accent == EVO_RGBA(0, 0xFF, 0, 255) &&
                evo_theme_current()->radius == 20, "theme.json");
    TEST_ASSERT(evo_plugin_theme_asset("icons/icon_home.png", &buf, &len) && len == 7 && memcmp(buf, "PNGDATA", 7) == 0,
                "its own icon");
    free(buf);
    const unsigned rev = evo_theme_revision();
    evo_plugin_theme_tick(2000);                      /* asks theme(ctx) */
    for (int t = 0; t < 600 && evo_theme_revision() == rev; ++t) { evo_plugins_poll(); usleep(5000); }
    TEST_ASSERT(evo_theme_current()->accent == EVO_RGBA(0xFF, 0, 0, 255), "theme(ctx) colours");
    TEST_ASSERT(strcmp(evo_theme_current()->name, "LIT") == 0, "the name cannot be changed");

    /* switched off while active: MIDNIGHT; on again: back */
    TEST_ASSERT(evo_plugins_set_enabled("org.x.lit", 0) == 0, "off");
    evo_plugin_theme_tick(3000);
    TEST_ASSERT(evo_theme_index() == 0 && evo_theme_count() == 2, "fell back to MIDNIGHT");
    TEST_ASSERT(evo_plugins_set_enabled("org.x.lit", 1) == 0, "on");
    TEST_ASSERT(wait_for(cond_themes_up, 3000), "running again");
    evo_plugin_theme_tick(4000);
    TEST_ASSERT(strcmp(evo_theme_current()->name, "LIT") == 0, "the choice comes back");
    evo_plugins_shutdown();
    usleep(50000);
    evo_theme_reset();
    TEST_PASS();
}

/* ---- #401 native built-ins: C providers listed with a switch ---- */

static void t_native(void)
{
    TEST_START("plugin: native built-in lists and switches a provider");
    evo_plugins_shutdown();             /* clean start even if a test before failed mid-way */
    system("rm -rf " ROOT);
    mkdir(ROOT, 0777);
    TEST_ASSERT(evo_plugins_add_native("xtream", "Xtream", "Xtream support", "../icons/icon_tv.png") == 0, "add");
    TEST_ASSERT(evo_plugins_add_native("xtream", "Xtream", "", NULL) != 0, "twice");
    TEST_ASSERT(evo_plugins_native_on("xtream") == 1, "before init: on");
    evo_plugins_set_root_for_test(ROOT, "0.14.5");
    evo_plugins_init(&kOps);
    evo_plugin_info_t info;
    int found = 0;
    for (int i = 0; i < evo_plugins_count(); ++i)
        if (evo_plugins_info(i, &info) == 0 && strcmp(info.id, "org.evo.provider.xtream") == 0) { found = 1; break; }
    TEST_ASSERT(found && info.native && info.builtin && info.enabled, "listed, on");
    TEST_ASSERT(info.state == EVO_PLUGIN_STATE_RUNNING && strcmp(info.version, "0.14.5") == 0, "running, EVO's version");
    TEST_ASSERT(strcmp(info.icon_path, "../icons/icon_tv.png") == 0, "icon");
    TEST_ASSERT(evo_plugins_call("org.evo.provider.xtream", "x", NULL, on_result, NULL) != 0, "no calls to a native");
    TEST_ASSERT(evo_plugins_native_on("xtream") && evo_plugins_native_on("plex"), "on; unlisted counts as on");
    TEST_ASSERT(evo_plugins_set_enabled("org.evo.provider.xtream", 0) == 0 && !evo_plugins_native_on("xtream"), "off");
    TEST_ASSERT(state_of("org.evo.provider.xtream") == EVO_PLUGIN_STATE_OFF, "off state");
    evo_plugins_shutdown();
    evo_plugins_init(&kOps);
    TEST_ASSERT(!evo_plugins_native_on("xtream"), "off after restart");
    TEST_ASSERT(evo_plugins_set_enabled("org.evo.provider.xtream", 1) == 0 && evo_plugins_native_on("xtream") &&
                state_of("org.evo.provider.xtream") == EVO_PLUGIN_STATE_RUNNING, "back on");
    TEST_ASSERT(evo_plugins_forget("org.evo.provider.xtream") != 0 && state_of("org.evo.provider.xtream") >= 0, "a native cannot be forgotten");
    evo_plugins_shutdown();
    usleep(50000);
    TEST_PASS();
}

/* ---- #401 built-in plugins' own rules, run from assets/plugins/ ---- */

/* Loads projects/evoplayer/assets/plugins/<id>/ (manifest + main.lua) into a VM. */
static evo_plugin_vm_t *builtin_vm(const char *id, char *err)
{
    char root[600], path[800];
    snprintf(root, sizeof root, "%s", __FILE__);                 /* <repo>/tests/test_cov_plugin.c */
    char *cut = strstr(root, "/tests/test_cov_plugin.c");
    if (!cut) { snprintf(err, 192, "no repo root"); return NULL; }
    *cut = 0;
    char *files[2] = {NULL, NULL};
    const char *names[2] = {"plugin.json", "main.lua"};
    for (int i = 0; i < 2; ++i) {
        snprintf(path, sizeof path, "%s/projects/evoplayer/assets/plugins/%s/%s", root, id, names[i]);
        FILE *f = fopen(path, "rb");
        if (!f) { snprintf(err, 192, "missing %s", path); free(files[0]); return NULL; }
        files[i] = (char *)calloc(1, 256 * 1024);
        fread(files[i], 1, 256 * 1024 - 1, f);
        fclose(f);
    }
    evo_plugin_manifest_t m;
    evo_plugin_vm_t *vm = NULL;
    if (evo_plugin_manifest_parse(files[0], "0.14.5", &m, err, 160) == 0) {
        vm = evo_plugin_vm_new(&m, NULL, NULL, NULL, &kOps);
        if (vm && evo_plugin_vm_load(vm, files[1], strlen(files[1]), err, 192) != EVO_PLUGIN_OK) {
            evo_plugin_vm_free(vm);
            vm = NULL;
        }
    }
    free(files[0]);
    free(files[1]);
    return vm;
}

static void t_builtin_episodes(void)
{
    TEST_START("plugin: built-in Episode Names reads names");
    char err[192] = "";
    evo_plugin_vm_t *vm = builtin_vm("org.evo.playback.episodes", err);
    TEST_ASSERT(vm, err);
    char *out = NULL;
    int rc = evo_plugin_vm_call(vm, "episodes",
        "[[\"Show.S01E02.mkv\",\"Show S01.E03 x264.mkv\",\"Show.S01E01E02.mkv\",\"Show.S01E01-E02.mkv\","
        "\"Show 1x02.mkv\",\"Movie.1920x1080.mkv\",\"Show.x264.mkv\",\"The Show Season 1 Episode 12.mkv\","
        "\"Operation.2019.mkv\",\"show.s2e5.avi\",\"Show.S12345E01.mkv\",\"Show 1x2.mkv\"]]",
        &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && out, err);
    const char *want =
        "[{\"season\":1,\"episode\":2,\"show\":\"show\"},{\"season\":1,\"episode\":3,\"show\":\"show\"},"
        "{\"season\":1,\"episode\":2,\"show\":\"show\"},{\"season\":1,\"episode\":2,\"show\":\"show\"},"
        "{\"season\":1,\"episode\":2,\"show\":\"show\"},false,false,"
        "{\"season\":1,\"episode\":12,\"show\":\"theshow\"},false,"
        "{\"season\":2,\"episode\":5,\"show\":\"show\"},false,false]";
    /* key order in a Lua table is not fixed: compare entry by entry */
    cJSON *got = cJSON_Parse(out), *exp = cJSON_Parse(want);
    int same = got && exp && cJSON_GetArraySize(got) == cJSON_GetArraySize(exp);
    for (int i = 0; same && i < cJSON_GetArraySize(exp); ++i) {
        cJSON *g = cJSON_GetArrayItem(got, i), *e = cJSON_GetArrayItem(exp, i);
        if (cJSON_IsFalse(e)) { same = cJSON_IsFalse(g); continue; }
        same = cJSON_IsObject(g) &&
               cJSON_GetObjectItem(g, "season")->valueint == cJSON_GetObjectItem(e, "season")->valueint &&
               cJSON_GetObjectItem(g, "episode")->valueint == cJSON_GetObjectItem(e, "episode")->valueint &&
               strcmp(cJSON_GetObjectItem(g, "show")->valuestring, cJSON_GetObjectItem(e, "show")->valuestring) == 0;
    }
    cJSON_Delete(got);
    cJSON_Delete(exp);
    TEST_ASSERT(same, out);
    free(out);
    rc = evo_plugin_vm_call(vm, "season_folders",
        "[[\"Season 02\",\"Series 2\",\"S2\",\"Season02\",\"Specials\",\"S2E1\",\"Show\",\"season_10\"]]",
        &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && out && strcmp(out, "[2,2,2,2,false,false,false,10]") == 0, out ? out : err);
    free(out);
    evo_plugin_vm_free(vm);
    TEST_PASS();
}

static void t_builtin_chapters(void)
{
    TEST_START("plugin: built-in Skip From Chapters marks");
    char err[192] = "";
    evo_plugin_vm_t *vm = builtin_vm("org.evo.skip.chapters", err);
    TEST_ASSERT(vm, err);
    char *out = NULL;
    int rc = evo_plugin_vm_call(vm, "markers",
        "[{\"duration\":1500,\"chapters\":[{\"title\":\"Recap\",\"start\":0},{\"title\":\"OP\",\"start\":60},"
        "{\"title\":\"Operation Part A\",\"start\":150},{\"title\":\"Opening\",\"start\":300},"
        "{\"title\":\"Scene\",\"start\":1000},{\"title\":\"Ending Credits\",\"start\":1400},"
        "{\"title\":\"Preview\",\"start\":1498}]}]",
        &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && out, err);
    evo_plugin_skip_mark_t mk[8];
    const int n = evo_plugin_skip_parse(out, 1500, mk, 8);
    /* Recap 0-60 and OP 60-150 are intros; "Operation" is not a word match;
     * "Opening" 300-1000 is 700 s: a scene; credits 1400-1498; Preview too short? no: not a keyword */
    TEST_ASSERT(n == 3, out);
    TEST_ASSERT(mk[0].kind == 1 && mk[0].start_sec == 0 && mk[0].end_sec == 60, "recap");
    TEST_ASSERT(mk[1].kind == 1 && mk[1].start_sec == 60 && mk[1].end_sec == 150, "op");
    TEST_ASSERT(mk[2].kind == 2 && mk[2].start_sec == 1400 && mk[2].end_sec == 1498, "credits");
    free(out);
    rc = evo_plugin_vm_call(vm, "markers", "[{\"duration\":100}]", &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && out && strcmp(out, "{}") == 0, out ? out : err);
    free(out);
    evo_plugin_vm_free(vm);
    TEST_PASS();
}

/* ---- #401 evo.secret: placeholders, fixed hosts, scrubbed replies ---- */

static char g_sec_req[1024];
static int  g_sec_401s, g_sec_refreshes, g_sec_token_n;

/* Echoes the request (URL and headers) back as the body, like a site that
 * repeats what it was sent; 401 while g_sec_401s > 0 for Bearer requests. */
static int sec_http(const char *method, const char *url, const char *body, const char **headers,
                    int nh, char **out, size_t *out_len, int *status)
{
    (void)method;
    snprintf(g_sec_req, sizeof g_sec_req, "%s|%s", url, body ? body : "");
    int bearer = 0;
    for (int i = 0; i < nh; ++i) {
        strncat(g_sec_req, "|", sizeof g_sec_req - strlen(g_sec_req) - 1);
        strncat(g_sec_req, headers[i], sizeof g_sec_req - strlen(g_sec_req) - 1);
        bearer |= strncmp(headers[i], "Authorization: Bearer", 21) == 0;
    }
    *status = 200;
    if (bearer && g_sec_401s > 0) { --g_sec_401s; *status = 401; }
    *out = strdup(g_sec_req);
    *out_len = strlen(g_sec_req);
    return 0;
}

static int sec_secret(const char *name, int mode, char *out, size_t cap)
{
    const char *v = NULL;
    if (strcmp(name, "subdl.api_key") == 0) v = "SDKEY123";
    if (strcmp(name, "opensubtitles.api_key") == 0) v = "OSKEY456";
    if (strcmp(name, "opensubtitles.token") == 0) {
        if (mode == EVO_SECRET_REFRESH) { ++g_sec_refreshes; ++g_sec_token_n; }
        v = g_sec_token_n ? "TOKEN-B" : "TOKEN-A";
    }
    if (!v) return -1;
    if (mode != EVO_SECRET_CHECK) snprintf(out, cap, "%s", v);
    return 0;
}

static void t_secrets(void)
{
    TEST_START("plugin: evo.secret never shows a key to the plugin");
    const char *man =
        "{\"id\":\"org.evo.sec\",\"name\":\"Sec\",\"version\":\"1.0.0\",\"api\":1,"
        "\"permissions\":[\"network:api.subdl.com\",\"network:api.opensubtitles.com\",\"network:evil.example\"]}";
    evo_plugin_manifest_t m;
    char err[192] = "";
    TEST_ASSERT(evo_plugin_manifest_parse(man, "0.14.0", &m, err, sizeof err) == 0, err);
    const evo_plugin_ops_t ops = {sec_http, fake_log, fake_toast, "0.14.0", sec_secret};
    evo_plugin_vm_t *vm = evo_plugin_vm_new(&m, NULL, NULL, NULL, &ops);
    TEST_ASSERT(vm, "vm");
    const char *code =
        "function get(u, name, hdr)\n"
        "  local s = evo.secret(name)\n"
        "  if not s then return 'NIL' end\n"
        "  local h = hdr and {[hdr] = s} or nil\n"
        "  local r, e = evo.http.get(u .. (hdr and '' or s), h)\n"
        "  if not r then return 'ERR ' .. e end\n"
        "  return s .. ' ' .. r.status .. ' ' .. r.body\n"
        "end\n"
        "function token(u)\n"
        "  local r, e = evo.http.post(u, '{}', {Authorization = 'Bearer ' .. evo.secret('opensubtitles.token')})\n"
        "  if not r then return 'ERR ' .. e end\n"
        "  return r.status .. ' ' .. r.body\n"
        "end\n";
    int rc = evo_plugin_vm_load(vm, code, strlen(code), err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK, err);
    char *out = NULL;

    /* the key reaches the site, the plugin sees only the placeholder */
    rc = evo_plugin_vm_call(vm, "get", "[\"https://api.subdl.com/x?api_key=\",\"subdl.api_key\"]", &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && out, err);
    TEST_ASSERT(strstr(g_sec_req, "api_key=SDKEY123"), g_sec_req);
    TEST_ASSERT(!strstr(out, "SDKEY123") && strstr(out, "api_key={{evo.secret:subdl.api_key}}"), out);
    free(out);

    /* in a header, with a host in another case */
    rc = evo_plugin_vm_call(vm, "get", "[\"https://API.OpenSubtitles.com/s\",\"opensubtitles.api_key\",\"Api-Key\"]",
                            &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && out && strstr(g_sec_req, "Api-Key: OSKEY456") && !strstr(out, "OSKEY456"), out ? out : err);
    free(out);

    /* another host, plain http, a look-alike host, user@host: refused before the network */
    const char *bad[] = {
        "[\"https://evil.example/?k=\",\"subdl.api_key\"]",
        "[\"http://api.subdl.com/?k=\",\"subdl.api_key\"]",
        "[\"https://api.subdl.com.evil.example/?k=\",\"subdl.api_key\"]",
        "[\"https://api.opensubtitles.com/?k=\",\"subdl.api_key\"]",
    };
    for (int i = 0; i < 4; ++i) {
        g_sec_req[0] = 0;
        rc = evo_plugin_vm_call(vm, "get", bad[i], &out, err, sizeof err);
        TEST_ASSERT(rc == EVO_PLUGIN_OK && out && strstr(out, "ERR ") && !g_sec_req[0], out ? out : err);
        free(out);
    }

    /* unknown names are nil; a hand-written placeholder for one is refused */
    rc = evo_plugin_vm_call(vm, "get", "[\"https://api.subdl.com/\",\"trakt.token\"]", &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && out && strcmp(out, "\"NIL\"") == 0, out ? out : err);
    free(out);
    TEST_ASSERT(evo_plugin_secret_host("subdl.api_key") && !evo_plugin_secret_host("nope"), "host table");

    /* the token: an expired one (401) is refreshed once and retried */
    g_sec_401s = 1;
    rc = evo_plugin_vm_call(vm, "token", "[\"https://api.opensubtitles.com/api/v1/download\"]", &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && out && strncmp(out, "\"200 ", 5) == 0 && g_sec_refreshes == 1, out ? out : err);
    TEST_ASSERT(strstr(g_sec_req, "Bearer TOKEN-B") && !strstr(out, "TOKEN-"), out);
    free(out);
    g_sec_401s = 5;                                  /* still 401 after the refresh: the plugin sees it */
    rc = evo_plugin_vm_call(vm, "token", "[\"https://api.opensubtitles.com/api/v1/download\"]", &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && out && strncmp(out, "\"401 ", 5) == 0 && g_sec_refreshes == 2, out ? out : err);
    free(out);
    g_sec_401s = 0;

    /* no secret source at all: evo.secret is nil */
    evo_plugin_vm_free(vm);
    vm = evo_plugin_vm_new(&m, NULL, NULL, NULL, &kOps);
    rc = evo_plugin_vm_load(vm, code, strlen(code), err, sizeof err);
    rc = evo_plugin_vm_call(vm, "get", "[\"https://api.subdl.com/\",\"subdl.api_key\"]", &out, err, sizeof err);
    TEST_ASSERT(rc == EVO_PLUGIN_OK && out && strcmp(out, "\"NIL\"") == 0, out ? out : err);
    free(out);
    evo_plugin_vm_free(vm);
    TEST_PASS();
}

/* ---- #401 built-in plugins: a newer installed copy wins, removing it falls back ---- */

static int builtin_info(evo_plugin_info_t *out)
{
    for (int i = 0; i < evo_plugins_count(); ++i)
        if (evo_plugins_info(i, out) == 0 && strcmp(out->id, "org.evo.builtin") == 0) return 1;
    return 0;
}

static int call_ping(const char *want)
{
    g_cb_count = 0;
    if (evo_plugins_call("org.evo.builtin", "ping", NULL, on_result, NULL) != 0) return 0;
    return wait_for(cond_one_cb, 3000) && strcmp(g_cb_json, want) == 0;
}

static void t_builtin_override(void)
{
    TEST_START("plugin: built-in overridden by newer copy, falls back");
    system("rm -rf " ROOT);
    mkdir(ROOT, 0777);
    evo_plugin_info_t info;

    /* an older (same-version) installed copy is ignored */
    make_plugin("org.evo.builtin",
                "{\"id\":\"org.evo.builtin\",\"name\":\"Built\",\"version\":\"1.0.0\",\"api\":1}",
                "function ping() return 'old' end");
    evo_plugins_set_root_for_test(ROOT, "0.14.0");
    evo_plugins_init(&kOps);
    TEST_ASSERT(builtin_info(&info) && info.builtin && !info.updated, "same version kept the built-in");
    TEST_ASSERT(wait_for(cond_builtin_running, 3000) && call_ping("\"pong\""), "built-in runs");
    evo_plugins_shutdown();

    /* a newer one replaces it at start, keeping the built-in icon */
    make_plugin("org.evo.builtin",
                "{\"id\":\"org.evo.builtin\",\"name\":\"Built\",\"version\":\"1.1.0\",\"api\":1}",
                "function ping() return 'new' end");
    write_file(ROOT "/org.evo.builtin/settings.json", "{\"a\":1}");
    evo_plugins_init(&kOps);
    TEST_ASSERT(evo_plugins_count() >= 1 && builtin_info(&info), "listed once");
    int seen = 0;
    evo_plugin_info_t any;
    for (int i = 0; i < evo_plugins_count(); ++i)
        if (evo_plugins_info(i, &any) == 0 && strcmp(any.id, "org.evo.builtin") == 0) ++seen;
    TEST_ASSERT(seen == 1, "two rows for one id");
    TEST_ASSERT(info.builtin && info.updated && strcmp(info.version, "1.1.0") == 0, "not updated");
    TEST_ASSERT(strcmp(info.icon_path, "../icons/icon_sparkles.png") == 0, info.icon_path);
    TEST_ASSERT(wait_for(cond_builtin_running, 3000) && call_ping("\"new\""), "installed copy runs");

    /* the Marketplace reinstalling the built-in's own version is refused */
    make_plugin("org.evo.builtin",
                "{\"id\":\"org.evo.builtin\",\"name\":\"Built\",\"version\":\"1.0.0\",\"api\":1}",
                "function ping() return 'old' end");
    char err[160] = "";
    TEST_ASSERT(evo_plugins_reload("org.evo.builtin", err, sizeof err) != 0 && strstr(err, "built-in"), err);

    /* removing the copy: back to the built-in, settings.json survives */
    TEST_ASSERT(evo_plugins_forget("org.evo.builtin") == 0, "forget");
    TEST_ASSERT(evo_market_remove_code(ROOT, "org.evo.builtin") == 0, "remove code");
    TEST_ASSERT(builtin_info(&info) && info.builtin && !info.updated && strcmp(info.version, "1.0.0") == 0, "not back");
    TEST_ASSERT(wait_for(cond_builtin_running, 3000) && call_ping("\"pong\""), "built-in after remove");
    FILE *f = fopen(ROOT "/org.evo.builtin/settings.json", "rb");
    TEST_ASSERT(f != NULL, "settings.json removed");
    if (f) fclose(f);
    f = fopen(ROOT "/org.evo.builtin/plugin.json", "rb");
    TEST_ASSERT(f == NULL, "plugin.json left");
    if (f) fclose(f);
    TEST_ASSERT(evo_plugins_forget("org.evo.builtin") != 0, "a plain built-in cannot be forgotten");

    /* a newer Marketplace install over the running built-in */
    make_plugin("org.evo.builtin",
                "{\"id\":\"org.evo.builtin\",\"name\":\"Built\",\"version\":\"2.0.0\",\"api\":1}",
                "function ping() return 'two' end");
    TEST_ASSERT(evo_plugins_reload("org.evo.builtin", err, sizeof err) == 0, err);
    TEST_ASSERT(builtin_info(&info) && info.updated && wait_for(cond_builtin_running, 3000) && call_ping("\"two\""), "reload");
    evo_plugins_shutdown();
    usleep(50000);
    TEST_PASS();
}

void test_cov_plugin(void)
{
    printf("\n--- Plugins (#397) ---\n");
    t_manifest_good();
    t_manifest_bad();
    t_semver();
    t_url_allowed();
    t_sandbox();
    t_instruction_limit();
    t_memory_limit();
    t_http_permission();
    t_secrets();
    t_builtin_episodes();
    t_builtin_chapters();
    t_json_and_log();
    t_settings_and_require();
    t_registry();
    t_builtin_override();
    t_events_watcher();
    t_notify_kinds();
    t_skip_parse();
    t_skip_watcher();
    t_skip_end_to_end();
    t_subs_mapping();
    t_subs_wait_from_worker();
    t_source_mapping();
    t_source_end_to_end();
    t_playback_tables();
    t_market_index();
    t_market_install();
    t_metadata();
    t_audio_dsp();
    t_audio_kind();
    t_themes();
    t_native();             /* last: natives stay registered */
}
