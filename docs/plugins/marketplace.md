# Plugins: the Marketplace

Settings → Plugins → **MARKETPLACE** lists the plugins in the catalog, with
their icons, versions, kinds and descriptions. Cross installs the plugin under
the cursor (or updates it when the catalog has a newer version); Triangle,
pressed twice within 3 s, removes an installed one. A plugin is usable as soon
as it is installed: no restart.

| Badge | Meaning |
|---|---|
| `INSTALLED` | This version is installed. |
| `UPDATE` | The catalog has a newer version; Cross updates it. |
| `NEEDS NEWER EVO` | The plugin's `min_evo` is newer than this EVO. |
| `COMING SOON` | A theme-only plugin (themes arrive with #399). |
| `WORKING...` | Being installed or removed. |

## The catalog

EVO reads one file, `index.json`, and the zips it names: no GitHub API, no
login. By default that is the evo-plugins repository
(`https://raw.githubusercontent.com/sainsaji/evo-plugins/main/index.json`).
A fork or a test server is chosen with one line in
`/data/evoplayer/plugins/.market.conf`:

```
url=http://192.168.0.13:8098/index.json
```

The last catalog that loaded is kept in `/data/evoplayer/plugins/.catalog/`
with the icons, so the Marketplace still lists plugins offline (the subtitle
says so), and installed plugins never need the network to run.

An entry (built by `tools/build_index.py` in the evo-plugins repo):
`id`, `name`, `version`, `api`, `min_evo`, `kinds`, `author`, `description`,
`permissions`, `icon` (URL), `zip` (URL), `sha256`, `size`. Entries without a
valid id, semver version, zip URL or sha256 are left out.

## Installing

All or nothing, on a worker thread:

1. Download the zip; its size and sha256 must match the catalog.
2. Unpack into `<plugins>/.tmp-<id>/`: relative paths only (no `..`, no
   absolute paths), at most 256 files and 8 MB, each file's CRC checked.
3. `plugin.json` must load as it would at start-up (api, `min_evo`,
   permissions) and name the same id and version as the catalog.
4. Move the installed folder aside, move the new one into place, delete the
   old one. If the move fails, the old folder goes back. The plugin's own
   `settings.json` is carried over, so an update keeps what it stored.
5. Back on the main thread, `evo_plugins_reload()` loads it and starts it if
   its switch is on.

A failed step leaves the installed version as it was and says why in a toast
("The download is damaged (checksum does not match)", "plugin.json: ...").

Removing stops the plugin (`evo_plugins_forget()`), then deletes its folder.

## Testing with a local catalog

`tools/plugin-catalog-server.sh` (on the PC, not in the container) builds the
catalog from a checkout of evo-plugins into `output/catalog-server/` with URLs
pointing at this PC, and serves it on port 8098. It prints the `url=` line for
`.market.conf`; `output/test-plugins/push.py --file` puts that file on the
console.

## Where the code is

| File | Role |
|---|---|
| `addons/src/evo_plugin_market.c` | `index.json`, zip, install, remove (host-tested: `t_market_index`, `t_market_install`) |
| `addons/src/evo_plugin_host.c` | `evo_plugins_reload()`, `evo_plugins_forget()` |
| `core/src/screens/PluginMarketScreen.cpp` | The screen, the download and install workers |
| `core/src/screens/SettingsScreen.cpp` | The MARKETPLACE row on the Plugins page |
