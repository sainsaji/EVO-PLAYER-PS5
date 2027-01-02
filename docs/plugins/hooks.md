# Plugins: hooks

A plugin lists the roles it fills in `plugin.json` (`"kinds": ["scrobbler",
"events"]`) and defines the matching global functions. Every hook is optional:
a missing function is skipped and does not count as a failed call. EVO queues
hook calls on the plugin's worker and never waits for them; each plugin holds at
most 64 queued calls, and anything past that is dropped.

Kinds that work today: `scrobbler`, `events`, `skip`, `subtitles`, `source`, `playback`, `metadata`. Coming next (#398):
`audio`; `theme` is #399. Any plugin can also have an options page (format.md, Options).

## The media table

Every playback hook gets one table describing what is playing:

| Field | Value |
|---|---|
| `title` | What the player shows; the file name for a local file without one. |
| `file` | The last path part, without `?query`. |
| `path` | Local path, or a URL with no credentials and no `?query`. A provider item is `evo://<provider>/<item_id>`, never its stream URL. |
| `provider`, `item_id` | The provider and its item id; `""` for a local file. |
| `live` | `true` for a live stream (no duration, never finished). |
| `position`, `duration` | Seconds, one decimal; `duration` is `0` when unknown. |
| `paused`, `finished` | Booleans. |

## `scrobbler`

| Function | When |
|---|---|
| `on_start(media)` | A file starts playing. |
| `on_pause(media)` / `on_resume(media)` | The user pauses or resumes. |
| `on_progress(media)` | Every 10 s while playing (not while paused, not after the end). |
| `on_finished(media)` | The end was reached, or playback stopped within 5 s of it. Once per file. |
| `on_stop(media)` | Always last, when playback closes or the next file starts. `media.finished` says whether it ended. |

## `events`

`on_event(name, data)`, where `name` is `playback_started`, `playback_paused`,
`playback_resumed`, `playback_finished` or `playback_stopped` (data = the media
table), or `app_started` once at launch (data = `{version}`). With `evo.http`
this covers web hooks (Home Assistant, Discord status).

```lua
function on_event(name, m)
  if name == "playback_started" then
    evo.http.post("https://ha.example.com/api/webhook/evo", evo.json.encode(m),
                  {["Content-Type"] = "application/json"})
  end
end
```

## `skip`

`markers(media)` returns the intro and credits of the file that just started,
for the skip button (Settings > Skip intros & credits: Off, Ask, Auto). EVO
asks once per file, as soon as its length is known, never for a live stream,
and does not wait: the button uses the marks from when they arrive.

Return a list of `{kind, start, stop}`, seconds:

| Field | Value |
|---|---|
| `kind` | `"intro"` or `"recap"` (button: Skip intro), `"credits"` or `"outro"` (Skip credits, or Next episode). |
| `start` | Where it begins. Negative counts from the end: `-90` is the last 90 s. |
| `stop` | Where it ends (`end` also works, as `["end"]`). Leave it out for "to the end". |

Anything shorter than 1 s, of another kind or without a `start` is dropped;
`{}` or `nil` means no marks. Several skip plugins add up (16 marks at most);
a mark overlapping one of the same kind that came first is dropped. The media
server's own segments win over plugins. The file's chapters come in the media
table as `chapters = {{title, start}, ...}`: the built-in **Skip From
Chapters** plugin (`assets/plugins/org.evo.skip.chapters`) turns titles like
Intro, Opening, OP, Recap, Credits, Ending, ED, Outro into marks (#401).

```lua
function markers(m)
  if m.duration < 300 then return {} end       -- not an episode
  return { {kind = "intro", start = 20, stop = 80}, {kind = "credits", start = -60} }
end
```

## `subtitles`

A subtitle site in the subtitle picker's SEARCH ONLINE list. Every site is a
plugin: Podnapisi, SubDL and OpenSubtitles ship built in (their `main.lua` in
`projects/evoplayer/assets/plugins/org.evo.subs.*` are worked examples, keys
included). EVO asks all running `subtitles` plugins at once and waits for the
answers within the search's 45 s limit.

`search(media)` gets:

| Field | Value |
|---|---|
| `title` | The title EVO read from the file name ("The Shawshank Redemption"), or the typed search. |
| `query` | The typed search, `""` for a search from the file name. |
| `year`, `season`, `episode` | From the file name; `0` when it has none. |
| `file`, `path` | The file name and its path (no passwords, no `?query`). |
| `moviehash` | The OpenSubtitles hash of a local file, `""` otherwise. |

It returns a list of candidates, or:

- `nil` when the plugin is not set up (no key): it is left out, and when every
  plugin says so the picker asks for a key;
- `{error = "..."}` when the site did not answer. EVO counts the site as down
  ("SITES DID NOT ANSWER" when all are) without blaming the plugin; an `error()`
  would count towards stopping it for the session.

A list of candidates: EVO shows `label` (or `name`, `release`,
`title`), `lang` (or `language`; a two-letter code like `en` ranks English
first) and `detail`; the whole table comes back to `download(candidate)` when
the user picks the row, so keep whatever you need in it (an id, a URL).

`download(candidate)` returns either the subtitle text (SRT, or `{text = ...}`),
or `{url = "https://..."}` for EVO to fetch (zip and gz are unpacked). The URL's
host must be in the plugin's network permissions. EVO saves the file next to
the video as `<video>.<lang>.srt` when it can (the data folder otherwise) and
loads it. On an expected failure (no account, a daily limit) show an
`evo.toast` and return `nil` rather than raising.

```lua
function search(m)
  local r = evo.http.get("https://subs.example.com/api?q=" .. m.title)
  local rows = {}
  for _, s in ipairs(evo.json.decode(r.body).items) do
    rows[#rows + 1] = {label = s.release, lang = s.lang, url = s.file}
  end
  return rows
end

function download(c) return {url = c.url} end
```

## `source`

A media source under Providers, drawn by EVO's shared provider screens
(shelves, search, stream picker, player). A running `source` plugin shows up in
the provider chooser under its name within half a second of starting, and
leaves it when it stops.

| Function | Returns |
|---|---|
| `list(parent_id, page)` | The rows under `parent_id` (`""` = the top): `{items = {...}, more = bool}` or a plain list. Folders at the top become shelves. |
| `search(query, page)` | The same, for the search screen. |
| `resolve(item_id)` | What to play: a URL, `{url, label, headers, ...}`, or a list of those (a list opens the stream picker). |

A row: `id` and `title` (or `name`) are required; `subtitle`, `overview` (or
`plot`), `poster`, `backdrop`, `logo` (http(s) images), `duration` (seconds),
`rating`, `folder = true`, `live = true`, `kind` (`"audio"`, `"channel"`).
Ids are the plugin's own strings; EVO never reads them.

A stream: `url` (http or https), `label`, `headers` (`{Referer = "..."}`),
`live`, `subtitle` (a text subtitle URL), `height`, `container`. Stream and
subtitle URLs must be within the plugin's network permissions, like
`evo.http`; others are dropped.

```lua
function list(parent, page)
  if parent == "" then return {items = {{id = "films", title = "Films", folder = true}}} end
  return {{id = "bbb", title = "Big Buck Bunny", duration = 596}}
end
function search(q) return {} end
function resolve(id) return {url = "https://test-streams.mux.dev/x36xhzz/x36xhzz.m3u8"} end
```

Large files over plain HTTP are read with six connections at once and need
their first 4 MB within 30 s; a very slow host (under ~150 KB/s) does better
with an HLS stream.

## `playback`

Player actions and rules. Holding Options in the player (a short press still
toggles the stats) opens the **player menu**, filled with what the running
`playback` plugins offer.

| Function | When | Returns |
|---|---|---|
| `actions(media)` | The player menu opens. | Rows: `{id, label, detail}` (`detail` defaults to the plugin's name). |
| `action(id, media)` | The user picks one of the plugin's rows. | Player commands, or nothing. |
| `on_tick(media)` | Every 5 s while a file plays. | Player commands, or nothing. |

Player commands: `{pause = true|false}`, `{stop = true}` (closes the video),
`{seek = seconds}`, `{seek_by = seconds}` (negative goes back), `{next = true}`,
`{previous = true}` (the next / previous episode, like holding R1 / L1). Use
`evo.toast` to tell the user what happened and `evo.now()` for timers.

```lua
local deadline
function actions(m) return {{id = "m30", label = "Sleep in 30 minutes"}} end
function action(id) deadline = evo.now() + 30 * 60 end
function on_tick(m)
  if deadline and evo.now() >= deadline then deadline = nil return {stop = true} end
end
```

### Episode names (`episodes`, `season_folders`)

A `playback` plugin may also read file names for next / previous episode
(#401). EVO lists the folder (USB, or an SMB/FTP share) on a worker when a
file starts, asks `episodes(names)` and, for season folders,
`season_folders(names)`, then picks the file after / before the one playing.

| Function | Gets | Returns, one entry per name |
|---|---|---|
| `episodes(names)` | file names | `{season, episode, show}` or `false`; `show` is the text before the marker, lower-case letters and digits |
| `season_folders(names)` | folder names | the season number, or `false` |

The first playback plugin that answers a list wins. The built-in **Episode
Names** plugin (`assets/plugins/org.evo.playback.episodes`) reads S01E02,
S01.E02, S01E01E02, 1x02, "Season 1 Episode 2" and "Season 02" / "Series 2" /
"S2" folders; a new naming style is a change there, not in EVO.

## `audio`

Presets for EVO's own audio effects (#402; `media/src/evo_audio_dsp.c`). Lua
never touches samples: it names values, EVO does the work on decoded audio
(never on bitstream passthrough).

`presets(media)` returns rows for the player menu (hold Options):

| Field | Value |
|---|---|
| `id`, `label` | Required. `detail` is the line under it. |
| `night` | 0..100: compression of loud passages (a peak compressor, half the reduction made up). |
| `dialogue` | 0..12 dB: the centre channel on 5.1/7.1, the 1.5 kHz speech band of the mid signal on stereo. |
| `bass`, `mid`, `treble` | -12..12 dB: shelf at 120 Hz, bell at 1 kHz, shelf at 8 kHz. |

The menu marks the active preset ON and adds "Audio effects off". EVO keeps the
pick in `<plugins>/.audio` and applies it again at the next start once the
plugin runs; a plugin switched off takes its effect with it. A soft limiter
keeps peaks under full scale; with every value neutral the samples are
untouched. Built-in example: **Sound Presets** (`org.evo.audio.presets`).

## `theme`

Colours, metrics and assets for the whole UI (#399). A theme plugin needs no
Lua: `plugin.json` with `"kinds": ["theme"]`, `theme.json` and `icon.png`.

- `theme.json`: the keys of a `.theme` file ([theming.md](../ui/theming.md)):
  `{"name": "SOLAR", "accent": "#FFB000", "radius": 14, ...}`; anything left
  out inherits from MIDNIGHT. `name` defaults to the plugin's name in capitals.
- Assets: a file at the same path as EVO's replaces it while the theme is on:
  `icons/<name>.png`, `wallpaper/<file>`, `fonts/<name>.ttf` (fonts at the next
  start).
- Optional Lua: `theme(ctx)` with `ctx = {hour, minute}` returns colour keys to
  change (not the name); asked when the theme becomes active and every 10 min.

Themes switch live in Settings > Interface > THEME. A theme.json that does not
parse leaves the plugin out; a theme switched off or removed while active
falls back to MIDNIGHT and comes back with the plugin. Preview on the host:
`EVO_HUI_THEME=<name or folder> ./tools/hui_preview.sh`. Built in: Carbon,
Ember, Aurora (`assets/plugins/org.evo.theme.*`).

## `metadata`

`lookup(media)` names a file that is not a media-server item (those come with
the server's own metadata). EVO asks every `metadata` plugin when the file
starts; the first answer with a title wins for that file.

Return `{title, show, year, season, episode, imdb, plot, poster, backdrop}`.
For an episode, `show` is the series and `title` the episode's name; for a
film, `title` and `year`. EVO then:

- shows it on the player's title line (the show or film; `S01E02 · <episode
  name>` or the year underneath);
- puts it in the media table every other plugin gets: `title` becomes the
  plugin's title, and `show`, `year`, `season`, `episode`, `imdb` are added
  (what a scrobbler needs). While a `metadata` plugin is running, `on_start`
  and `playback_started` wait for its answer (at most 3 s), so a scrobbler's
  first call already has these fields.

```lua
function lookup(m)        -- m.file = "Heat.1995.1080p.mkv"
  return {title = "Heat", year = 1995, imdb = "tt0113277"}
end
```

For a local file without a plugin, the media table's `title` is the cleaned
title the player shows ("The Shawshank Redemption (1994)"), not the file name.

## Where the code is

`addons/src/evo_plugin_events.c` watches the playback state that
`Application.cpp` hands it once a frame (only while a `scrobbler`, `events` or
`skip` plugin is running) and queues the calls with `evo_plugins_notify()`
(`evo_plugin_host.c`). For `skip` it calls `evo_plugin_skip_begin()`
(`evo_plugin_skip.c`), which asks with `evo_plugins_call_kind()` and keeps the
merged marks; `PlayerScreen.cpp` (`take_plugin_segments`) reads them once a
frame. `subtitles`: `evo_websub.c` asks the plugins from its search and
download workers with `evo_plugins_call_async()` / `evo_plugins_pending_wait()`;
the tables are read in `evo_plugin_subs.c`. `source`: `evo_plugin_source.c`
(static provider slots, `evo_provider_register_dynamic()` in
`evo_provider_mgr.c`, synced from `Application.cpp`). `playback`:
`core/src/screens/PlayerMenuScreen.cpp` (the menu), `on_tick` and
`applyPluginCommands()` in `PlayerScreen.cpp`, tables in `evo_plugin_playback.c`.
`metadata`: `evo_plugin_meta.c`, asked from the watcher; `plugin_meta_for()` in
`PlayerScreen.cpp` puts it on the title line.
Host tests: `t_events_watcher`,
`t_notify_kinds`, `t_subs_mapping`, `t_subs_wait_from_worker`, `t_skip_parse`,
`t_skip_watcher`, `t_skip_end_to_end`, `t_source_mapping`, `t_source_end_to_end`,
`t_playback_tables`, `t_metadata`
in `tests/test_cov_plugin.c`.
