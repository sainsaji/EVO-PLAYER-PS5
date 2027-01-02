/*
 * evo_plugin_lua - one sandboxed Lua 5.4 state per plugin (#397).
 *
 * The sandbox: only the base, coroutine, math, string, table and utf8
 * libraries, minus load/loadfile/dofile and string.dump (no bytecode, no file
 * access). io, os, package and debug are not even compiled in. What a plugin
 * can reach is the `evo` table:
 *
 *   evo.version, evo.api, evo.plugin.{id,name,version}
 *   evo.log(...)                      print() goes here too
 *   evo.toast([title,] msg)
 *   evo.http.get(url [, headers])     -> {ok, status, body} | nil, err
 *   evo.http.post(url, body [, headers])
 *   evo.json.decode(s) / encode(v), evo.json.null
 *   evo.secret(name)                  a placeholder for a key EVO holds, or nil (#401)
 *   evo.settings.get(key [, default]) / set(key, value)   ("settings" permission)
 *   require(name)                     the plugin's own <name>.lua
 *
 * Limits: a custom allocator caps the whole state's memory, a count hook caps
 * VM instructions per load or call. Either one kills the state for good: the
 * hook then fires every instruction and raises again, so a plugin's pcall
 * cannot swallow the stop. Everything that can raise runs under lua_pcall, so
 * nothing reaches Lua's panic handler (which would abort EVO).
 */
#include "evo_plugin.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "cJSON.h"
#include "lua/lauxlib.h"
#include "lua/lua.h"
#include "lua/lualib.h"

#define HOOK_STEP       1000
#define JSON_MAX_DEPTH  64
#define DECODE_MAX      (8u * 1024u * 1024u)
#define LOG_LINES_MAX   200     /* per load or call */
#define TOAST_QUEUE     8
#define SETTINGS_MAX    (64u * 1024u)
#define HEADERS_MAX     16
#define REQUIRE_MAX     (1024u * 1024u)

struct evo_plugin_vm {
    lua_State             *L;
    evo_plugin_manifest_t  m;
    evo_plugin_ops_t       ops;
    evo_plugin_limits_t    lim;
    size_t                 mem_used;
    unsigned long long     instr_used;
    int                    killed;
    char                   kill_reason[48];
    int                    log_lines;
    char                   dir[256];
    char                   settings_path[256];
    cJSON                 *settings;      /* loaded on first use */
    int                    settings_loaded;
    struct { char title[64]; char msg[192]; } toast[TOAST_QUEUE];
    int                    toast_head, toast_count;
};

static const char kVmKey = 0;      /* registry key: the vm pointer */
static const char kNullKey = 0;    /* evo.json.null sentinel (light userdata) */

static evo_plugin_vm_t *vm_of(lua_State *L)
{
    void *ud = NULL;
    lua_getallocf(L, &ud);
    return (evo_plugin_vm_t *)ud;
}

static void vm_hook(lua_State *L, lua_Debug *ar);

static void vm_kill(evo_plugin_vm_t *vm, const char *why)
{
    if (!vm->killed) {
        vm->killed = 1;
        snprintf(vm->kill_reason, sizeof vm->kill_reason, "%s", why);
    }
    /* lua_sethook is safe to call from anywhere, the allocator included */
    if (vm->L) lua_sethook(vm->L, vm_hook, LUA_MASKCOUNT, 1);
}

static void *vm_alloc(void *ud, void *ptr, size_t osize, size_t nsize)
{
    evo_plugin_vm_t *vm = (evo_plugin_vm_t *)ud;
    const size_t old = ptr ? osize : 0;    /* with ptr NULL, osize is a type tag */
    if (nsize == 0) {
        free(ptr);
        vm->mem_used -= old;
        return NULL;
    }
    if (nsize > old && vm->mem_used - old + nsize > vm->lim.mem_cap) {
        vm_kill(vm, "memory limit");
        return NULL;
    }
    void *np = realloc(ptr, nsize);
    if (!np) return NULL;
    vm->mem_used = vm->mem_used - old + nsize;
    return np;
}

static void vm_hook(lua_State *L, lua_Debug *ar)
{
    (void)ar;
    evo_plugin_vm_t *vm = vm_of(L);
    if (!vm->killed) {
        vm->instr_used += HOOK_STEP;
        if (vm->instr_used <= vm->lim.instr_budget) return;
        vm_kill(vm, "ran too long");
    }
    /* every instruction from now on raises, in whichever coroutine runs */
    lua_sethook(L, vm_hook, LUA_MASKCOUNT, 1);
    luaL_error(L, "plugin stopped: %s", vm->kill_reason);
}

/* ------------------------------------------------------------------ */
/* a malloc'd pointer owned by the Lua stack: freed by __gc if a Lua error
 * unwinds past the C code that made it                                */

typedef struct { void *p; void (*fn)(void *); } box_t;

static int box_gc(lua_State *L)
{
    box_t *b = (box_t *)lua_touserdata(L, 1);
    if (b && b->p) { b->fn(b->p); b->p = NULL; }
    return 0;
}

static box_t *box_push(lua_State *L, void *p, void (*fn)(void *))
{
    box_t *b = (box_t *)lua_newuserdatauv(L, sizeof *b, 0);
    b->p = NULL;
    b->fn = fn;
    if (luaL_newmetatable(L, "evo.box")) {
        lua_pushcfunction(L, box_gc);
        lua_setfield(L, -2, "__gc");
    }
    lua_setmetatable(L, -2);
    b->p = p;
    return b;
}

static void box_release(box_t *b)
{
    if (b->p) { b->fn(b->p); b->p = NULL; }
}

static void cjson_free(void *p) { cJSON_Delete((cJSON *)p); }
static void plain_free(void *p) { free(p); }

/* ------------------------------------------------------------------ */
/* JSON <-> Lua                                                        */

static void push_null(lua_State *L) { lua_pushlightuserdata(L, (void *)&kNullKey); }
static int is_null(lua_State *L, int idx)
{
    return lua_islightuserdata(L, idx) && lua_touserdata(L, idx) == (void *)&kNullKey;
}

/* null_as_nil: function arguments get nil, evo.json.decode gets evo.json.null */
static void json_to_lua(lua_State *L, const cJSON *j, int depth, int null_as_nil)
{
    if (depth > JSON_MAX_DEPTH) luaL_error(L, "json: nested too deep");
    luaL_checkstack(L, 4, "json: nested too deep");
    if (cJSON_IsNull(j) || cJSON_IsInvalid(j)) {
        if (null_as_nil) lua_pushnil(L); else push_null(L);
    } else if (cJSON_IsBool(j)) {
        lua_pushboolean(L, cJSON_IsTrue(j));
    } else if (cJSON_IsNumber(j)) {
        const double d = j->valuedouble;
        if (d == (double)(long long)d && d > -9007199254740992.0 && d < 9007199254740992.0)
            lua_pushinteger(L, (lua_Integer)d);
        else
            lua_pushnumber(L, d);
    } else if (cJSON_IsString(j)) {
        lua_pushstring(L, j->valuestring ? j->valuestring : "");
    } else if (cJSON_IsArray(j)) {
        lua_createtable(L, cJSON_GetArraySize(j), 0);
        lua_Integer i = 1;
        const cJSON *c;
        cJSON_ArrayForEach(c, j) {
            json_to_lua(L, c, depth + 1, 0);
            lua_rawseti(L, -2, i++);
        }
    } else {
        lua_newtable(L);
        const cJSON *c;
        cJSON_ArrayForEach(c, j) {
            if (!c->string) continue;
            json_to_lua(L, c, depth + 1, 0);
            lua_setfield(L, -2, c->string);
        }
    }
}

/* 1..n with nothing else = a JSON array; an empty table is an object */
static int table_is_array(lua_State *L, int idx, lua_Integer *n_out)
{
    const lua_Integer n = (lua_Integer)lua_rawlen(L, idx);
    if (n <= 0) return 0;
    lua_Integer count = 0;
    lua_pushnil(L);
    while (lua_next(L, idx)) {
        lua_pop(L, 1);
        if (!lua_isinteger(L, -1)) { lua_pop(L, 1); return 0; }
        const lua_Integer k = lua_tointeger(L, -1);
        if (k < 1 || k > n) { lua_pop(L, 1); return 0; }
        ++count;
    }
    *n_out = n;
    return count == n;
}

static cJSON *lua_to_json(lua_State *L, int idx, int depth)
{
    idx = lua_absindex(L, idx);
    if (depth > JSON_MAX_DEPTH) luaL_error(L, "json: nested too deep (a cycle?)");
    luaL_checkstack(L, 4, "json: nested too deep");
    switch (lua_type(L, idx)) {
    case LUA_TNIL: return cJSON_CreateNull();
    case LUA_TBOOLEAN: return cJSON_CreateBool(lua_toboolean(L, idx));
    case LUA_TNUMBER: {
        const double d = lua_tonumber(L, idx);
        if (d != d || d - d != 0) luaL_error(L, "json: cannot encode nan or inf");
        return cJSON_CreateNumber(d);
    }
    case LUA_TSTRING: return cJSON_CreateString(lua_tostring(L, idx));
    case LUA_TLIGHTUSERDATA:
        if (is_null(L, idx)) return cJSON_CreateNull();
        break;
    case LUA_TTABLE: {
        lua_Integer n = 0;
        if (table_is_array(L, idx, &n)) {
            cJSON *arr = cJSON_CreateArray();
            box_t *b = box_push(L, arr, cjson_free);
            for (lua_Integer i = 1; i <= n; ++i) {
                lua_rawgeti(L, idx, i);
                cJSON *c = lua_to_json(L, -1, depth + 1);
                lua_pop(L, 1);
                if (c) cJSON_AddItemToArray(arr, c);
            }
            b->p = NULL;        /* the caller owns it now */
            lua_pop(L, 1);
            return arr;
        }
        cJSON *obj = cJSON_CreateObject();
        box_t *b = box_push(L, obj, cjson_free);
        lua_pushnil(L);
        while (lua_next(L, idx)) {
            char numkey[32];
            const char *key;
            if (lua_type(L, -2) == LUA_TSTRING) {
                key = lua_tostring(L, -2);
            } else if (lua_type(L, -2) == LUA_TNUMBER) {
                if (lua_isinteger(L, -2))
                    snprintf(numkey, sizeof numkey, "%lld", (long long)lua_tointeger(L, -2));
                else
                    snprintf(numkey, sizeof numkey, "%.14g", lua_tonumber(L, -2));
                key = numkey;
            } else {
                luaL_error(L, "json: table keys must be strings or numbers");
                return NULL;
            }
            cJSON *c = lua_to_json(L, -1, depth + 1);
            lua_pop(L, 1);
            if (c) cJSON_AddItemToObject(obj, key, c);
        }
        b->p = NULL;
        lua_pop(L, 1);
        return obj;
    }
    default: break;
    }
    luaL_error(L, "json: cannot encode a %s", luaL_typename(L, idx));
    return NULL;
}

static int l_json_decode(lua_State *L)
{
    size_t len = 0;
    const char *s = luaL_checklstring(L, 1, &len);
    if (len > DECODE_MAX) return luaL_error(L, "json: input too big");
    cJSON *j = cJSON_ParseWithLength(s, len);
    if (!j) {
        lua_pushnil(L);
        lua_pushstring(L, "json: not valid JSON");
        return 2;
    }
    box_t *b = box_push(L, j, cjson_free);
    json_to_lua(L, j, 0, 0);
    box_release(b);
    return 1;
}

static int l_json_encode(lua_State *L)
{
    luaL_checkany(L, 1);
    cJSON *j = lua_to_json(L, 1, 0);
    box_t *b = box_push(L, j, cjson_free);
    char *out = cJSON_PrintUnformatted(j);
    box_release(b);
    if (!out) return luaL_error(L, "json: out of memory");
    box_t *ob = box_push(L, out, plain_free);
    lua_pushstring(L, out);
    box_release(ob);
    return 1;
}

/* ------------------------------------------------------------------ */
/* log, toast, print                                                   */

static void join_args(lua_State *L, int from, char *out, size_t cap)
{
    size_t used = 0;
    out[0] = 0;
    const int top = lua_gettop(L);
    for (int i = from; i <= top; ++i) {
        size_t n = 0;
        const char *s = luaL_tolstring(L, i, &n);
        if (i > from && used + 1 < cap) out[used++] = '\t';
        if (used + n >= cap) n = cap - used - 1;
        memcpy(out + used, s, n);
        used += n;
        out[used] = 0;
        lua_pop(L, 1);
    }
}

static int l_log(lua_State *L)
{
    evo_plugin_vm_t *vm = vm_of(L);
    if (vm->log_lines > LOG_LINES_MAX) return 0;
    char line[1024];
    if (++vm->log_lines > LOG_LINES_MAX)
        snprintf(line, sizeof line, "(log limit reached; further lines dropped)");
    else
        join_args(L, 1, line, sizeof line);
    if (vm->ops.log) vm->ops.log(vm->m.id, 0, line);
    return 0;
}

/* evo.now(): seconds on a monotonic clock (for timers and timing; os is not in the sandbox). */
static int l_now(lua_State *L)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    lua_pushnumber(L, (lua_Number)ts.tv_sec + (lua_Number)ts.tv_nsec / 1e9);
    return 1;
}

static int l_toast(lua_State *L)
{
    evo_plugin_vm_t *vm = vm_of(L);
    const char *title, *msg;
    if (lua_gettop(L) >= 2) {
        title = luaL_checkstring(L, 1);
        msg = luaL_checkstring(L, 2);
    } else {
        title = vm->m.name;
        msg = luaL_checkstring(L, 1);
    }
    if (vm->toast_count >= TOAST_QUEUE) return 0;
    const int slot = (vm->toast_head + vm->toast_count) % TOAST_QUEUE;
    snprintf(vm->toast[slot].title, sizeof vm->toast[slot].title, "%s", title);
    snprintf(vm->toast[slot].msg, sizeof vm->toast[slot].msg, "%s", msg);
    ++vm->toast_count;
    return 0;
}

int evo_plugin_vm_take_toast(evo_plugin_vm_t *vm, char *title, size_t tcap, char *msg, size_t mcap)
{
    if (!vm || vm->toast_count == 0) return 0;
    snprintf(title, tcap, "%s", vm->toast[vm->toast_head].title);
    snprintf(msg, mcap, "%s", vm->toast[vm->toast_head].msg);
    vm->toast_head = (vm->toast_head + 1) % TOAST_QUEUE;
    --vm->toast_count;
    return 1;
}

/* ------------------------------------------------------------------ */
/* evo.http                                                            */

static void free_headers(void *p)
{
    char **h = (char **)p;
    for (int i = 0; i < HEADERS_MAX && h[i]; ++i) free(h[i]);
    free(h);
}

/* ------------------------------------------------------------------ */
/* evo.secret (#401): placeholders that only EVO turns into keys        */

#define SECRET_PRE   "{{evo.secret:"
#define SECRET_POST  "}}"
#define SECRET_USE_MAX 4
#define SECRET_VAL_MAX 1024

static const struct { const char *name, *host; } k_secrets[] = {
    {"subdl.api_key", "api.subdl.com"},
    {"opensubtitles.api_key", "api.opensubtitles.com"},
    {"opensubtitles.token", "api.opensubtitles.com"},
};

const char *evo_plugin_secret_host(const char *name)
{
    if (!name) return NULL;
    for (size_t i = 0; i < sizeof k_secrets / sizeof k_secrets[0]; ++i)
        if (strcmp(k_secrets[i].name, name) == 0) return k_secrets[i].host;
    return NULL;
}

static int l_secret(lua_State *L)
{
    evo_plugin_vm_t *vm = vm_of(L);
    const char *name = luaL_checkstring(L, 1);
    char none[1];
    if (!evo_plugin_secret_host(name) || !vm->ops.secret ||
        vm->ops.secret(name, EVO_SECRET_CHECK, none, sizeof none) != 0) {
        lua_pushnil(L);
        return 1;
    }
    lua_pushfstring(L, SECRET_PRE "%s" SECRET_POST, name);
    return 1;
}

typedef struct {
    int  n;
    char name[SECRET_USE_MAX][48];
    char value[SECRET_USE_MAX][SECRET_VAL_MAX];
} secret_use_t;

/* "https://HOST[:port]/..." -> 1 when HOST is exactly `host` (any case). */
static int url_host_is(const char *url, const char *host)
{
    if (strncmp(url, "https://", 8) != 0) return 0;
    const char *h = url + 8;
    size_t n = 0;
    while (h[n] && h[n] != '/' && h[n] != ':' && h[n] != '?' && h[n] != '#') ++n;
    if (n != strlen(host) || memchr(h, '@', n)) return 0;
    for (size_t i = 0; i < n; ++i) {
        char c = h[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c != host[i]) return 0;
    }
    return 1;
}

/* The value of secret `name` for this request (fetched once per request). */
static const char *secret_value(evo_plugin_vm_t *vm, secret_use_t *su, const char *name,
                                int refresh, char *err, size_t errcap)
{
    for (int i = 0; i < su->n; ++i)
        if (strcmp(su->name[i], name) == 0) return su->value[i];
    if (su->n >= SECRET_USE_MAX) { snprintf(err, errcap, "too many secrets"); return NULL; }
    char *v = su->value[su->n];
    const int mode = refresh && strcmp(name, "opensubtitles.token") == 0 ? EVO_SECRET_REFRESH : EVO_SECRET_GET;
    if (!vm->ops.secret || vm->ops.secret(name, mode, v, SECRET_VAL_MAX) != 0 || !v[0]) {
        snprintf(err, errcap, "%s is not set or was refused", name);
        return NULL;
    }
    if (strpbrk(v, "\r\n")) { snprintf(err, errcap, "%s is not usable", name); return NULL; }
    snprintf(su->name[su->n], sizeof su->name[su->n], "%s", name);
    ++su->n;
    return v;
}

/* A malloc'd copy of s with every placeholder replaced; NULL with err when a
 * placeholder is unknown or not allowed for `url`. */
static char *secret_subst(evo_plugin_vm_t *vm, secret_use_t *su, const char *url, const char *s,
                          int refresh, char *err, size_t errcap)
{
    size_t cap = strlen(s) + 1, len = 0;
    char *out = (char *)malloc(cap);
    if (!out) { snprintf(err, errcap, "out of memory"); return NULL; }
    const char *p = s;
    for (;;) {
        const char *m = strstr(p, SECRET_PRE);
        const size_t lit = m ? (size_t)(m - p) : strlen(p);
        const char *val = "";
        const char *next = p + lit;
        if (m) {
            const char *nb = m + sizeof SECRET_PRE - 1;
            const char *end = strstr(nb, SECRET_POST);
            char name[48];
            if (!end || (size_t)(end - nb) >= sizeof name) { snprintf(err, errcap, "bad secret placeholder"); free(out); return NULL; }
            memcpy(name, nb, (size_t)(end - nb));
            name[end - nb] = 0;
            const char *host = evo_plugin_secret_host(name);
            if (!host) { snprintf(err, errcap, "unknown secret %s", name); free(out); return NULL; }
            if (!url_host_is(url, host)) { snprintf(err, errcap, "%s only goes to https://%s", name, host); free(out); return NULL; }
            val = secret_value(vm, su, name, refresh, err, errcap);
            if (!val) { free(out); return NULL; }
            next = end + sizeof SECRET_POST - 1;
        }
        const size_t need = len + lit + strlen(val) + 1;
        if (need > cap) {
            cap = need * 2;
            char *g = (char *)realloc(out, cap);
            if (!g) { free(out); snprintf(err, errcap, "out of memory"); return NULL; }
            out = g;
        }
        memcpy(out + len, p, lit);
        len += lit;
        memcpy(out + len, val, strlen(val));
        len += strlen(val);
        out[len] = 0;
        if (!m) break;
        p = next;
    }
    return out;
}

/* Replaces every used secret value in the reply with its placeholder. */
static char *secret_scrub(char *resp, size_t *len, const secret_use_t *su)
{
    for (int i = 0; i < su->n && resp; ++i) {
        const char *v = su->value[i];
        const size_t vl = strlen(v);
        if (vl < 4 || *len < vl) continue;
        char mark[80];
        snprintf(mark, sizeof mark, SECRET_PRE "%s" SECRET_POST, su->name[i]);
        const size_t ml = strlen(mark);
        size_t hits = 0;
        for (size_t k = 0; k + vl <= *len; ++k)
            if (resp[k] == v[0] && memcmp(resp + k, v, vl) == 0) { ++hits; k += vl - 1; }
        if (!hits) continue;
        const size_t nl = *len - hits * vl + hits * ml;
        char *o = (char *)malloc(nl + 1);
        if (!o) { memset(resp, 0, *len); *len = 0; return resp; }   /* never leak it */
        size_t w = 0;
        for (size_t k = 0; k < *len;) {
            if (k + vl <= *len && resp[k] == v[0] && memcmp(resp + k, v, vl) == 0) {
                memcpy(o + w, mark, ml); w += ml; k += vl;
            } else {
                o[w++] = resp[k++];
            }
        }
        o[w] = 0;
        free(resp);
        resp = o;
        *len = w;
    }
    return resp;
}

static int do_http(lua_State *L, const char *method, int url_idx, int body_idx, int hdr_idx)
{
    evo_plugin_vm_t *vm = vm_of(L);
    const int opt_idx = hdr_idx + 1;
    /* pin the argument slots: a missing headers or options argument must read
     * as nil, not as whatever this function pushes next */
    lua_settop(L, opt_idx);
    /* {max = bytes}: only the first bytes of the body reach Lua, so a plugin
     * reading the head of a big feed stays inside its memory limit */
    lua_Integer max_body = 0;
    if (!lua_isnoneornil(L, opt_idx)) {
        luaL_checktype(L, opt_idx, LUA_TTABLE);
        lua_getfield(L, opt_idx, "max");
        if (!lua_isnil(L, -1)) max_body = luaL_checkinteger(L, -1);
        lua_pop(L, 1);
    }
    const char *url = luaL_checkstring(L, url_idx);
    const char *body = body_idx ? luaL_checkstring(L, body_idx) : NULL;
    if (!evo_plugin_url_allowed(&vm->m, url)) {
        lua_pushnil(L);
        lua_pushfstring(L, "network permission missing for %s", url);
        return 2;
    }
    if (!vm->ops.http) {
        lua_pushnil(L);
        lua_pushstring(L, "no network");
        return 2;
    }
    char **hdrs = (char **)calloc(HEADERS_MAX + 1, sizeof *hdrs);
    if (!hdrs) return luaL_error(L, "out of memory");
    box_t *hb = box_push(L, hdrs, free_headers);
    int nh = 0;
    if (hdr_idx && !lua_isnoneornil(L, hdr_idx)) {
        luaL_checktype(L, hdr_idx, LUA_TTABLE);
        lua_pushnil(L);
        while (lua_next(L, hdr_idx)) {
            if (nh >= HEADERS_MAX) return luaL_error(L, "too many headers (max %d)", HEADERS_MAX);
            if (lua_type(L, -2) != LUA_TSTRING || lua_type(L, -1) != LUA_TSTRING)
                return luaL_error(L, "headers must be name = value strings");
            const char *k = lua_tostring(L, -2), *v = lua_tostring(L, -1);
            if (strpbrk(k, "\r\n:") || strpbrk(v, "\r\n"))
                return luaL_error(L, "bad header %s", k);
            const size_t n = strlen(k) + strlen(v) + 3;
            hdrs[nh] = (char *)malloc(n);
            if (!hdrs[nh]) return luaL_error(L, "out of memory");
            snprintf(hdrs[nh], n, "%s: %s", k, v);
            ++nh;
            lua_pop(L, 1);
        }
    }
    char *resp = NULL;
    size_t resp_len = 0;
    int status = 0;
    int rc;
    int has_secret = strstr(url, SECRET_PRE) || (body && strstr(body, SECRET_PRE));
    for (int i = 0; i < nh && !has_secret; ++i) has_secret = strstr(hdrs[i], SECRET_PRE) != NULL;
    if (!has_secret) {
        rc = vm->ops.http(method, url, body, (const char **)hdrs, nh, &resp, &resp_len, &status);
    } else {
        /* #401: no Lua call in here, so plain frees are safe */
        secret_use_t *su = (secret_use_t *)calloc(1, sizeof *su);
        char serr[160] = "";
        rc = -1;
        for (int attempt = 0; su && attempt < 2; ++attempt) {
            su->n = 0;
            char *surl = secret_subst(vm, su, url, url, attempt, serr, sizeof serr);
            char *sbody = surl && body ? secret_subst(vm, su, url, body, attempt, serr, sizeof serr) : NULL;
            char *sh[HEADERS_MAX] = {0};
            int ok = surl && (!body || sbody);
            for (int i = 0; ok && i < nh; ++i) ok = (sh[i] = secret_subst(vm, su, url, hdrs[i], attempt, serr, sizeof serr)) != NULL;
            int token = 0;
            for (int i = 0; i < su->n; ++i) token |= strcmp(su->name[i], "opensubtitles.token") == 0;
            if (ok) {
                free(resp);
                resp = NULL;
                resp_len = 0;
                rc = vm->ops.http(method, surl, sbody, (const char **)sh, nh, &resp, &resp_len, &status);
            }
            free(surl);
            free(sbody);
            for (int i = 0; i < nh; ++i) free(sh[i]);
            if (!ok) { rc = -1; break; }
            if (!(token && status == 401 && attempt == 0)) break;   /* expired token: log in again */
        }
        if (su) resp = secret_scrub(resp, &resp_len, su);
        free(su);
        if (serr[0]) {
            box_release(hb);
            free(resp);
            lua_pushnil(L);
            lua_pushstring(L, serr);
            return 2;
        }
    }
    box_release(hb);
    if (rc < 0) {
        free(resp);
        lua_pushnil(L);
        lua_pushfstring(L, "request failed (%d)", rc);
        return 2;
    }
    box_t *rb = box_push(L, resp, plain_free);
    int truncated = 0;
    if (max_body > 0 && resp && resp_len > (size_t)max_body) {
        resp_len = (size_t)max_body;
        truncated = 1;
    }
    lua_createtable(L, 0, 4);
    if (truncated) {
        lua_pushboolean(L, 1);
        lua_setfield(L, -2, "truncated");
    }
    lua_pushboolean(L, status >= 200 && status < 300);
    lua_setfield(L, -2, "ok");
    lua_pushinteger(L, status);
    lua_setfield(L, -2, "status");
    lua_pushlstring(L, resp ? resp : "", resp ? resp_len : 0);
    lua_setfield(L, -2, "body");
    box_release(rb);
    return 1;
}

static int l_http_get(lua_State *L) { return do_http(L, "GET", 1, 0, 2); }
static int l_http_post(lua_State *L) { return do_http(L, "POST", 1, 2, 3); }

/* ------------------------------------------------------------------ */
/* evo.settings                                                        */

static void settings_load(evo_plugin_vm_t *vm)
{
    if (vm->settings_loaded) return;
    vm->settings_loaded = 1;
    FILE *f = vm->settings_path[0] ? fopen(vm->settings_path, "rb") : NULL;
    if (f) {
        char *buf = (char *)malloc(SETTINGS_MAX + 1);
        if (buf) {
            const size_t n = fread(buf, 1, SETTINGS_MAX, f);
            buf[n] = 0;
            vm->settings = cJSON_Parse(buf);
            free(buf);
        }
        fclose(f);
    }
    if (!cJSON_IsObject(vm->settings)) {
        cJSON_Delete(vm->settings);
        vm->settings = cJSON_CreateObject();
    }
}

static int settings_save(evo_plugin_vm_t *vm)
{
    char *out = cJSON_PrintUnformatted(vm->settings);
    if (!out) return -1;
    const size_t n = strlen(out);
    if (n > SETTINGS_MAX) { free(out); return -1; }
    char tmp[272];
    snprintf(tmp, sizeof tmp, "%s.tmp", vm->settings_path);
    FILE *f = fopen(tmp, "wb");
    int rc = -1;
    if (f) {
        rc = fwrite(out, 1, n, f) == n ? 0 : -1;
        if (fclose(f) != 0) rc = -1;
        if (rc == 0) {
            remove(vm->settings_path);
            rc = rename(tmp, vm->settings_path);
        }
    }
    free(out);
    return rc;
}

static evo_plugin_vm_t *settings_vm(lua_State *L)
{
    evo_plugin_vm_t *vm = vm_of(L);
    if (!vm->m.perm_settings) luaL_error(L, "the plugin has no \"settings\" permission");
    if (!vm->settings_path[0]) luaL_error(L, "settings are not available");
    settings_load(vm);
    if (!vm->settings) luaL_error(L, "out of memory");
    return vm;
}

static int l_settings_get(lua_State *L)
{
    const char *key = luaL_checkstring(L, 1);
    evo_plugin_vm_t *vm = settings_vm(L);
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(vm->settings, key);
    if (!v || cJSON_IsNull(v)) {
        lua_settop(L, 2);      /* the default, or nil */
        return 1;
    }
    json_to_lua(L, v, 0, 1);
    return 1;
}

/* EVO's cJSON has no case-sensitive delete: find the index, delete by it. */
static int settings_remove(cJSON *obj, const char *key)
{
    int i = 0;
    const cJSON *c;
    cJSON_ArrayForEach(c, obj) {
        if (c->string && strcmp(c->string, key) == 0) {
            cJSON_DeleteItemFromArray(obj, i);
            return 1;
        }
        ++i;
    }
    return 0;
}

static int l_settings_set(lua_State *L)
{
    const char *key = luaL_checkstring(L, 1);
    evo_plugin_vm_t *vm = settings_vm(L);
    if (strlen(key) == 0 || strlen(key) > 64) return luaL_error(L, "settings key must be 1-64 characters");
    const int t = lua_type(L, 2);
    cJSON *v = NULL;
    if (t == LUA_TNIL || t == LUA_TNONE) {
        settings_remove(vm->settings, key);
    } else if (t == LUA_TBOOLEAN) {
        v = cJSON_CreateBool(lua_toboolean(L, 2));
    } else if (t == LUA_TNUMBER) {
        v = cJSON_CreateNumber(lua_tonumber(L, 2));
    } else if (t == LUA_TSTRING) {
        size_t n = 0;
        const char *s = lua_tolstring(L, 2, &n);
        if (n > 4096) return luaL_error(L, "settings value too long (max 4096)");
        v = cJSON_CreateString(s);
    } else {
        return luaL_error(L, "settings values are strings, numbers or booleans");
    }
    if (v) {
        if (cJSON_GetArraySize(vm->settings) >= 128 && !cJSON_GetObjectItemCaseSensitive(vm->settings, key)) {
            cJSON_Delete(v);
            return luaL_error(L, "too many settings (max 128)");
        }
        settings_remove(vm->settings, key);
        cJSON_AddItemToObject(vm->settings, key, v);
    }
    lua_pushboolean(L, settings_save(vm) == 0);
    return 1;
}

/* ------------------------------------------------------------------ */
/* require: the plugin's own files only                                */

static int l_require(lua_State *L)
{
    evo_plugin_vm_t *vm = vm_of(L);
    const char *name = luaL_checkstring(L, 1);
    const size_t nl = strlen(name);
    if (nl == 0 || nl > 64) return luaL_error(L, "require: bad module name");
    for (const char *p = name; *p; ++p)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '_'))
            return luaL_error(L, "require: bad module name '%s' (letters, digits, _)", name);
    lua_getfield(L, LUA_REGISTRYINDEX, "evo.modules");
    lua_getfield(L, -1, name);
    if (!lua_isnil(L, -1)) return 1;
    lua_pop(L, 1);
    if (!vm->dir[0]) return luaL_error(L, "require: module '%s' not found", name);

    char path[340];
    snprintf(path, sizeof path, "%s/%s.lua", vm->dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) return luaL_error(L, "require: module '%s' not found", name);
    char *buf = (char *)malloc(REQUIRE_MAX + 1);
    if (!buf) { fclose(f); return luaL_error(L, "out of memory"); }
    box_t *b = box_push(L, buf, plain_free);
    const size_t n = fread(buf, 1, REQUIRE_MAX + 1, f);
    fclose(f);
    if (n > REQUIRE_MAX) return luaL_error(L, "require: %s.lua is over 1 MB", name);
    char chunk[80];
    snprintf(chunk, sizeof chunk, "@%s.lua", name);
    if (luaL_loadbufferx(L, buf, n, chunk, "t") != LUA_OK) return lua_error(L);
    box_release(b);
    lua_call(L, 0, 1);
    if (lua_isnil(L, -1)) { lua_pop(L, 1); lua_pushboolean(L, 1); }
    lua_pushvalue(L, -1);
    lua_setfield(L, -4, name);     /* evo.modules[name] = result */
    return 1;
}

/* ------------------------------------------------------------------ */
/* state setup                                                         */

static int setup_state(lua_State *L)
{
    evo_plugin_vm_t *vm = (evo_plugin_vm_t *)lua_touserdata(L, 1);
    static const luaL_Reg libs[] = {
        {LUA_GNAME, luaopen_base},         {LUA_COLIBNAME, luaopen_coroutine},
        {LUA_TABLIBNAME, luaopen_table},   {LUA_STRLIBNAME, luaopen_string},
        {LUA_MATHLIBNAME, luaopen_math},   {LUA_UTF8LIBNAME, luaopen_utf8},
    };
    for (size_t i = 0; i < sizeof libs / sizeof libs[0]; ++i) {
        luaL_requiref(L, libs[i].name, libs[i].func, 1);
        lua_pop(L, 1);
    }
    lua_pushlightuserdata(L, vm);
    lua_rawsetp(L, LUA_REGISTRYINDEX, &kVmKey);
    lua_newtable(L);
    lua_setfield(L, LUA_REGISTRYINDEX, "evo.modules");

    /* no bytecode, no files */
    static const char *const drop[] = {"load", "loadfile", "dofile"};
    for (size_t i = 0; i < sizeof drop / sizeof drop[0]; ++i) {
        lua_pushnil(L);
        lua_setglobal(L, drop[i]);
    }
    lua_getglobal(L, "string");
    lua_pushnil(L);
    lua_setfield(L, -2, "dump");
    lua_pop(L, 1);

    lua_pushcfunction(L, l_log);
    lua_setglobal(L, "print");
    lua_pushcfunction(L, l_require);
    lua_setglobal(L, "require");

    lua_newtable(L);   /* evo */
    lua_pushstring(L, vm->ops.evo_version ? vm->ops.evo_version : "0.0.0");
    lua_setfield(L, -2, "version");
    lua_pushinteger(L, EVO_PLUGIN_API_VERSION);
    lua_setfield(L, -2, "api");

    lua_createtable(L, 0, 3);
    lua_pushstring(L, vm->m.id);
    lua_setfield(L, -2, "id");
    lua_pushstring(L, vm->m.name);
    lua_setfield(L, -2, "name");
    lua_pushstring(L, vm->m.version);
    lua_setfield(L, -2, "version");
    lua_setfield(L, -2, "plugin");

    lua_pushcfunction(L, l_log);
    lua_setfield(L, -2, "log");
    lua_pushcfunction(L, l_toast);
    lua_setfield(L, -2, "toast");
    lua_pushcfunction(L, l_now);
    lua_setfield(L, -2, "now");
    lua_pushcfunction(L, l_secret);
    lua_setfield(L, -2, "secret");

    static const luaL_Reg http[] = {{"get", l_http_get}, {"post", l_http_post}, {NULL, NULL}};
    luaL_newlib(L, http);
    lua_setfield(L, -2, "http");

    static const luaL_Reg json[] = {{"decode", l_json_decode}, {"encode", l_json_encode}, {NULL, NULL}};
    luaL_newlib(L, json);
    push_null(L);
    lua_setfield(L, -2, "null");
    lua_setfield(L, -2, "json");

    static const luaL_Reg settings[] = {{"get", l_settings_get}, {"set", l_settings_set}, {NULL, NULL}};
    luaL_newlib(L, settings);
    lua_setfield(L, -2, "settings");

    lua_setglobal(L, "evo");
    return 0;
}

static void copy_err(lua_State *L, char *err, size_t cap)
{
    if (!err || !cap) return;
    const char *msg = lua_tostring(L, -1);
    snprintf(err, cap, "%s", msg ? msg : "(error is not a string)");
}

evo_plugin_vm_t *evo_plugin_vm_new(const evo_plugin_manifest_t *m, const char *dir,
                                   const char *settings_path,
                                   const evo_plugin_limits_t *limits,
                                   const evo_plugin_ops_t *ops)
{
    evo_plugin_vm_t *vm = (evo_plugin_vm_t *)calloc(1, sizeof *vm);
    if (!vm) return NULL;
    vm->m = *m;
    if (ops) vm->ops = *ops;
    vm->lim.mem_cap = limits && limits->mem_cap ? limits->mem_cap : EVO_PLUGIN_DEFAULT_MEM_CAP;
    vm->lim.instr_budget = limits && limits->instr_budget ? limits->instr_budget : EVO_PLUGIN_DEFAULT_BUDGET;
    if (dir) snprintf(vm->dir, sizeof vm->dir, "%s", dir);
    if (settings_path) snprintf(vm->settings_path, sizeof vm->settings_path, "%s", settings_path);

    vm->L = lua_newstate(vm_alloc, vm);
    if (!vm->L) { free(vm); return NULL; }
    lua_pushcfunction(vm->L, setup_state);
    lua_pushlightuserdata(vm->L, vm);
    if (lua_pcall(vm->L, 1, 0, 0) != LUA_OK) {
        evo_plugin_vm_free(vm);
        return NULL;
    }
    lua_sethook(vm->L, vm_hook, LUA_MASKCOUNT, HOOK_STEP);
    return vm;
}

static int finish(evo_plugin_vm_t *vm, int rc, char *err, size_t errcap)
{
    if (rc == LUA_OK) return EVO_PLUGIN_OK;
    if (vm->killed) {
        if (err && errcap) snprintf(err, errcap, "stopped: %s", vm->kill_reason);
        lua_settop(vm->L, 0);
        return EVO_PLUGIN_KILLED;
    }
    copy_err(vm->L, err, errcap);
    lua_settop(vm->L, 0);
    return EVO_PLUGIN_ERROR;
}

static void begin(evo_plugin_vm_t *vm)
{
    vm->instr_used = 0;
    vm->log_lines = 0;
    lua_settop(vm->L, 0);
}

int evo_plugin_vm_load(evo_plugin_vm_t *vm, const char *code, size_t len, char *err, size_t errcap)
{
    if (!vm || vm->killed) {
        if (err && errcap) snprintf(err, errcap, "stopped");
        return EVO_PLUGIN_KILLED;
    }
    begin(vm);
    int rc = luaL_loadbufferx(vm->L, code, len, "@main.lua", "t");
    if (rc == LUA_OK) rc = lua_pcall(vm->L, 0, 0, 0);
    return finish(vm, rc, err, errcap);
}

typedef struct {
    const char *fn;
    const char *args_json;
    char       *out;
    int         nofunc;
} call_ctx_t;

static int do_call(lua_State *L)
{
    call_ctx_t *c = (call_ctx_t *)lua_touserdata(L, 1);
    lua_settop(L, 0);
    if (lua_getglobal(L, c->fn) != LUA_TFUNCTION) {
        c->nofunc = 1;
        return 0;
    }
    int nargs = 0;
    if (c->args_json && *c->args_json) {
        cJSON *a = cJSON_Parse(c->args_json);
        if (!cJSON_IsArray(a)) {
            cJSON_Delete(a);
            return luaL_error(L, "arguments are not a JSON array");
        }
        box_t *b = box_push(L, a, cjson_free);
        lua_insert(L, 1);                  /* keep the box under the function */
        const cJSON *it;
        cJSON_ArrayForEach(it, a) {
            json_to_lua(L, it, 0, 1);
            ++nargs;
        }
        lua_call(L, nargs, 1);
        box_release(b);
    } else {
        lua_call(L, 0, 1);
    }
    cJSON *r = lua_to_json(L, -1, 0);
    box_t *rb = box_push(L, r, cjson_free);
    c->out = cJSON_PrintUnformatted(r);
    box_release(rb);
    if (!c->out) return luaL_error(L, "out of memory");
    return 0;
}

int evo_plugin_vm_call(evo_plugin_vm_t *vm, const char *fn, const char *args_json,
                       char **out_json, char *err, size_t errcap)
{
    if (out_json) *out_json = NULL;
    if (!vm || vm->killed) {
        if (err && errcap) snprintf(err, errcap, "stopped");
        return EVO_PLUGIN_KILLED;
    }
    begin(vm);
    call_ctx_t c = {fn, args_json, NULL, 0};
    lua_pushcfunction(vm->L, do_call);
    lua_pushlightuserdata(vm->L, &c);
    const int rc = lua_pcall(vm->L, 1, 0, 0);
    const int st = finish(vm, rc, err, errcap);
    if (st != EVO_PLUGIN_OK) {
        free(c.out);
        return st;
    }
    if (c.nofunc) {
        if (err && errcap) snprintf(err, errcap, "no function %s", fn);
        return EVO_PLUGIN_NOFUNC;
    }
    if (out_json) *out_json = c.out;
    else free(c.out);
    return EVO_PLUGIN_OK;
}

int evo_plugin_vm_killed(const evo_plugin_vm_t *vm) { return vm ? vm->killed : 1; }
size_t evo_plugin_vm_mem_used(const evo_plugin_vm_t *vm) { return vm ? vm->mem_used : 0; }

void evo_plugin_vm_free(evo_plugin_vm_t *vm)
{
    if (!vm) return;
    if (vm->L) lua_close(vm->L);
    cJSON_Delete(vm->settings);
    free(vm);
}
