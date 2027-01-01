# Plugins: hooks

A plugin lists the roles it fills in `plugin.json` (`"kinds": ["scrobbler",
"events"]`) and defines the matching global functions. Every hook is optional:
a missing function is skipped and does not count as a failed call. EVO queues
hook calls on the plugin's worker and never waits for them; each plugin holds at
most 64 queued calls, and anything past that is dropped.

Kinds that work today: `scrobbler`, `events`. Coming next (#398): `skip`,
`subtitles`, `source`, `playback`, `metadata`, `audio`; `theme` is #399.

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

## Where the code is

`addons/src/evo_plugin_events.c` watches the playback state that
`Application.cpp` hands it once a frame (only while a `scrobbler` or `events`
plugin is running) and queues the calls with `evo_plugins_notify()`
(`evo_plugin_host.c`). Host tests: `t_events_watcher`, `t_notify_kinds` in
`tests/test_cov_plugin.c`.
