# Plugins: format, sandbox and the `evo` table

EVO runs plugins written in Lua 5.4. This page is the reference for writing one
and for how EVO runs it. The hooks a plugin can provide (subtitles, metadata,
skip and the rest) come with #398; themes with #399; the Marketplace with #400.

## A plugin is a folder

```
/data/evoplayer/plugins/org.example.hello/
  plugin.json    manifest (required)
  main.lua       runs when the plugin loads (required)
  icon.png       256x256 PNG, shown in Settings -> Plugins
  util.lua       optional: loaded with require('util')
  settings.json  written by EVO: what the plugin stored with evo.settings
```

The folder name must be the plugin's `id`.

**Built-in plugins** (#401) are the same folders under
`projects/evoplayer/assets/plugins/<id>/`, embedded by
`tools/bundle_rml_assets.py` and registered at start
(`evo_plugins_register_bundled()`); they are listed first with BUILT-IN. Today:
Podnapisi, SubDL and OpenSubtitles (`org.evo.subs.*`), Skip From Chapters,
Episode Names, Sound Presets and the themes Carbon, Ember and Aurora. A theme
may come without main.lua (data only: nothing runs). EVO's C providers (IPTV,
Xtream, Emby, Jellyfin, Plex, Stremio, Nuvio) are listed too, as
`BUILT-IN, NATIVE` (`org.evo.provider.<id>`): no Lua, just a switch that hides
the provider everywhere. An installed copy with
the same id runs instead only when its version is higher (the row then says
BUILT-IN, UPDATED); an older or equal one is ignored. Removing that copy in the
Marketplace deletes its files but keeps `settings.json`, and the built-in runs
again. A plain built-in cannot be removed, only switched off.

## plugin.json

```json
{
  "id": "org.example.hello",
  "name": "Hello",
  "version": "1.0.0",
  "api": 1,
  "author": "You",
  "description": "One line for the Settings page.",
  "kinds": ["events"],
  "permissions": ["network:api.example.com", "network:*.cdn.example.com", "settings"],
  "min_evo": "0.14.0"
}
```

| Field | Rule |
|---|---|
| `id` | Required. Reverse-DNS: lower-case letters, digits, `_` and `-`, at least one dot (`org.example.hello`). |
| `name` | Required, under 64 characters. |
| `version` | Required, semver (`1.0.0`, `1.0.0-beta`). |
| `api` | Required, a whole number no higher than EVO's plugin API (today 1). |
| `author`, `description` | Optional. |
| `kinds` | Optional list of the roles the plugin fills; see [hooks.md](hooks.md). |
| `permissions` | `network:<host>` (exact host; `*.host` also covers `host`; `*` is any host), `settings`, `playback`. Anything else is refused. |
| `min_evo` | Optional semver; an older EVO does not load the plugin. |

A manifest that breaks a rule shows the plugin as "NOT LOADED: <reason>" in
Settings -> Plugins and in `evo.log`; EVO carries on.

## The sandbox

Each plugin gets its own Lua state on its own worker thread (1 MB stack), never
the render thread.

- **Libraries:** base, coroutine, math, string, table, utf8. `io`, `os`,
  `package` and `debug` are not compiled in. `load`, `loadfile`, `dofile` and
  `string.dump` are removed: no bytecode, no file access.
- **Memory:** 16 MB for the whole state (custom allocator).
- **Time:** 200 million VM instructions per load or call (about 1-2 s of Lua).
  Time spent waiting in `evo.http` does not count.
- **Stuck in C:** a call that has not returned after 60 s (a pathological
  `string.find` pattern runs inside C, where the instruction count cannot see
  it) is abandoned: the caller gets an error and the plugin is disabled.
- **Errors:** a plugin that fails to load, hits a limit, or has 5 failed calls
  is disabled for the session and logged once. The switch in Settings ->
  Plugins restarts it. A limit stop cannot be caught with `pcall`: once hit,
  every instruction raises until the plugin has unwound.
- **Logging:** at most 200 `evo.log` lines per load or call.

## The `evo` table (API 1)

| Call | What it does |
|---|---|
| `evo.version`, `evo.api` | EVO's version (`"0.14.5"`) and the plugin API (`1`). |
| `evo.plugin.id / name / version` | The plugin's own manifest values. |
| `evo.log(...)` | One line in `evo.log` as `[plugin <id>] ...`. `print` does the same. |
| `evo.toast([title,] msg)` | A toast on screen; the title defaults to the plugin's name. |
| `evo.now()` | Seconds on a monotonic clock, for timers and timing (the sandbox has no `os`). |
| `evo.http.get(url [, headers [, {max = bytes}]])` | Returns `{ok, status, body}`, or `nil, err`. `headers` is `{["Name"] = "value"}`, at most 16. With `max`, the body is cut to its first bytes before it enters Lua and `truncated = true` is set (a podcast feed can be 20 MB; the plugin has 16 MB). |
| `evo.http.post(url, body [, headers [, {max = bytes}]])` | The same, as a POST. |
| `evo.secret(name)` | A placeholder for a key EVO holds, or `nil` when it is not set. See below. |
| `evo.json.decode(s)` / `evo.json.encode(v)` | JSON. A JSON `null` decodes to `evo.json.null`; an empty table encodes as `{}`. |
| `evo.settings.get(key [, default])` / `set(key, value)` | Per-plugin storage in its `settings.json` (needs the `settings` permission). Values are strings (up to 4096 bytes), numbers or booleans; `nil` deletes. At most 128 keys. |
| `require(name)` | Loads the plugin's own `<name>.lua` (letters, digits, `_`). |

`evo.http` only reaches hosts the manifest lists (checked before any network
access; URLs with a `user@` part are refused). Requests go through `evo_net`,
so they get its connect deadline and read timeouts. An HTTP error status is an
answer, not a failure: a 406 comes back as `{ok = false, status = 406}`; `nil`
means no answer at all (DNS, connect, TLS).

### Keys: `evo.secret`

A plugin never sees a key or token. `evo.secret(name)` returns the text
`{{evo.secret:<name>}}`; put it in a URL, header or body and `evo.http`
replaces it with the real value, only on an `https` request to the secret's own
host. That host is fixed in EVO (`evo_plugin_secret_host()`), not taken from
the manifest, so a plugin cannot send a key anywhere else. The value is
replaced by the placeholder again in the reply before Lua sees it.

| Name | Goes to | Value |
|---|---|---|
| `subdl.api_key` | `api.subdl.com` | The SubDL key from Settings |
| `opensubtitles.api_key` | `api.opensubtitles.com` | The OpenSubtitles key from Settings |
| `opensubtitles.token` | `api.opensubtitles.com` | A login token: EVO logs in with the account from Settings on first use, and again once when a request with it gets a 401 |

The values live where Settings has always kept them
(`opensubtitles.json`, `subdl.json` in the data folder); `evo_websub_secret()`
reads them.

## Options (any kind)

Square on a running plugin in Settings → Plugins opens its **options page**.
EVO asks `options()` for the rows and hands changes to `set_option(key, value)`;
the plugin keeps the values itself with `evo.settings`.

| Row field | Value |
|---|---|
| `key`, `label` | Required. |
| `kind` | `"text"` (the keyboard; `value` shown), `"secret"` (the keyboard starts empty, the value is never shown), `"toggle"` (`value` true/false; Cross flips it), `"action"` (a button; Cross sends `true`). |
| `value`, `detail` | The current value; a line of help. |

`set_option` may return a string, shown as a toast ("Address saved"). EVO asks
`options()` again after every change.

```lua
function options()
  return {{key = "url", label = "Address", kind = "text", value = evo.settings.get("url", "")},
          {key = "test", label = "Send a test", kind = "action"}}
end
function set_option(key, value)
  if key == "url" then evo.settings.set("url", value) return "Saved" end
end
```

## How EVO calls a plugin

`evo_plugins_call(id, fn, args_json, cb, user)` queues a call to the global
function `fn`; the JSON array in `args_json` becomes its arguments. The first
return value comes back JSON-encoded to `cb` on the main thread during
`evo_plugins_poll()`, the way `evo_net` callbacks come back in
`evo_net_poll()`. The hooks ([hooks.md](hooks.md)) are built on this:
`evo_plugins_notify(kind, fn, args_json)` queues a call with no result on every
running plugin that declares `kind`.

## Where the code is

| File | Role |
|---|---|
| `addons/include/evo_plugin.h` | The whole API: manifest, vm, registry |
| `addons/src/evo_plugin_manifest.c` | `plugin.json`, semver, the network permission |
| `addons/src/evo_plugin_lua.c` | The sandboxed state and the `evo` table |
| `addons/src/evo_plugin_host.c` | Folder scan, worker threads, watchdog, `state.conf` (the on/off switches) |
| `addons/src/evo_plugin_glue.c` | EVO's services: `evo_net`, `evo.log`, toasts |
| `addons/src/evo_plugin_events.c` | Playback state -> `scrobbler` and `events` hooks |
| `addons/src/lua/` | Lua 5.4.7, unchanged; `evo_lua_user.h` is force-included |
| `core/src/screens/SettingsScreen.cpp` | Settings -> Plugins (`buildPluginDefs`) |
| `tests/test_cov_plugin.c` | Host tests: manifest, sandbox, limits, permissions, registry |

Plugins start once `/data` is reachable (at boot, or after a late unjail) and
stop on quit. The app module links Lua's maths functions statically, so Lua adds
no libc imports (checked against `pie-imports.txt`).

## Trying one on the console

Copy the folder to `/data/evoplayer/plugins/<id>/` over FTP (port 2121) with EVO
closed, launch, and read `evo-remote.sh log plugin`.
