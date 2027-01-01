/*
 * Lua plugins (#397): manifest parsing, semver, the network permission, the
 * sandbox, the instruction and memory limits, the evo table, and the registry
 * end to end (folders on disk, worker threads, results on the polling thread).
 */
#include "evo_plugin.h"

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

static const evo_plugin_ops_t kOps = {fake_http, fake_log, fake_toast, "0.14.0"};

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
        "function post(u) local r = evo.http.post(u, 'a=1') return r.status end\n", 0, 0, err, &rc);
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
    t_json_and_log();
    t_settings_and_require();
    t_registry();
    t_events_watcher();
    t_notify_kinds();
}
