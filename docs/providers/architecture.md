# Provider Architecture

How EVO Player connects to a media source that is not the USB stick, and why a
provider brings its own UI instead of EVO drawing one for it.

Implemented by #90. What each provider does and how it is set up is in
[media-servers.md](media-servers.md); this page is the seam they share. Per-provider
stories follow under the `addons` label and build on this seam rather than extending it.

---

## 1. The rule this exists to enforce

**The 0.6/0.7 Emby integration was wrong because EVO drew a custom UI for it.** A
nine-row D-pad list that looked like EVO and nothing like Emby, re-authored by hand for
every new source, could not express what those services look like: a channel guide is a
grid, a library is a poster wall.

So a provider is two halves with a hard line between them:

| Layer | Owner | Delivery |
|---|---|---|
| Auth, catalog, search, link resolution, progress reporting | in-binary C behind `evo_provider_t` | compiled into the app module |
| Screens, layout, navigation | EVO's provider host and the kit | one layout per kind of service (`mediaserver`, `iptv`, `xtream`, a plain grid for the rest), picked from the provider's `ui_embedded` name; section 5 |

There is no per-provider C++ screen: every provider shares one `ProviderHostScreen`,
and every provider with a catalog draws on one shared **shelves** layout (below), drawn by
the kit ([../ui/hui-kit.md](../ui/hui-kit.md)). A provider whose UI is its own website uses
`CAP_WEBUI` and the system browser instead ([web-ui.md](web-ui.md)).

**EVO supplies playback and the screens; a provider supplies content.**

---

## 2. Files

| Path | What it is |
|---|---|
| `addons/include/evo_provider.h` | the vtable, the data types, `EVO_PROVIDER_API_VERSION` |
| `addons/src/evo_provider_mgr.c` | the static provider table, enable flags, the resolver chain |
| `addons/include/evo_provider_bundle.h` | the provider cache directory, path safety, the art registry API |
| `addons/src/evo_provider_bundle.c` | path safety and the cache directory (plus the SHA-256 the plugin Marketplace uses) |
| `addons/src/provider_iptv.c` | the IPTV provider — M3U/M3U8, group folders, XMLTV now/next |
| `addons/src/provider_emby.c` | Emby on the vtable; `addon_emby.c` keeps its own API |
| `addons/src/provider_{jellyfin,plex,stremio,nuvio,xtream}.c`, `xtream_epg.c` | the other providers ([media-servers.md](media-servers.md)) |
| `ui_kit/src/evo_provider_host.cpp` | the provider host: rows, cursor, folders, input, artwork requests |
| `ui_kit/src/evo_hui_provider.cpp` | the shelves layout, drawn by the kit |
| `ui_kit/src/evo_provider_art.cpp`, `evo_ui_textures.cpp` | remote artwork → kit textures, LRU |
| `core/src/screens/ProviderHostScreen.cpp` | the one screen class every provider shares |
| `tools/provider-server.sh` | serves a test playlist and guide to the console |

---

## 3. Runtime constraints (app module, not payload)

EVO is the `PPSA99039` app module. There is no payload heap and no 3.5 GB.

| Capability | Status on the app module |
|---|---|
| BSD sockets, DNS | native; `socket()`, `connect()`, `getaddrinfo()` all work |
| TLS | static OpenSSL from the pacbrew sysroot. `-lssl -lcrypto` are in the shipping binary and have been since 0.6 |
| FFmpeg network | **on since #90** — `--enable-network --enable-openssl`, protocols `http,https,tcp,tls,crypto`, demuxers `hls` and `dash` |
| JSON | `cJSON`, compiled unconditionally |
| Memory | three pools, none of them 3.5 GB; see [../hardware/memory-budget.md](../hardware/memory-budget.md). Decoded provider artwork is capped by an LRU byte budget (`EVO_BUNDLE_MAX_TEXTURE_BYTES`) |
| Writable storage | `/data/evoplayer` once `evo_jailbreak_self()` lands; `/download0/evoplayer` before that and it does **not** survive a relaunch (#46) |

Three consequences that are easy to get wrong:

- **`dash` needs libxml2**, which needs libiconv. Both are in the pacbrew
  prefix, and both are now in the link lists (`Makefile`,
  `build-evoplayer.sh`, `package-app.sh`). Forgetting one turns a provider
  change into an FFmpeg-looking link failure.
- **Nothing may block the 60 Hz loop.** Every provider call returns
  immediately and completes through a callback delivered by `evo_net_poll()`,
  which `Application.cpp` already pumps once per frame.
- **The demux thread must never block on DNS.** Provider URLs reach FFmpeg only
  after `resolve()` has produced an `http(s)` URL, and the open goes through
  `evo_stream_io_open()`, which sets a 5 s timeout. A hung network open would
  wedge the app slot the way a hung decode call does (#39).

---

## 4. The provider vtable

`evo_provider_t` (`addons/include/evo_provider.h`). Read the header — it is the
normative version. In summary:

```c
init / shutdown / is_configured      lifecycle; init() must not touch the network
auth                                 CAP_AUTH
list_catalog(parent_id, page, cb)    CAP_CATALOG
search(query, page, cb)              CAP_SEARCH
resolve(item_id, cb)                 CAP_RESOLVE -> evo_stream_choice_t[]
report_progress(id, pos, dur, state) CAP_PROGRESS
web_ui_url()                         CAP_WEBUI
get_source / set_source              CAP_CONFIG
```

A capability bit with a NULL slot behind it is rejected at startup, so a
mismatch is a log line and a disabled provider rather than a null call inside a
screen the user just opened.

**`resolve` is what makes Torbox and Real-Debrid fit.** They contribute no
catalog at all — only a link resolver. `evo_provider_resolve_chain()` resolves
an item with its own provider and, if the best choice comes back with
`needs_resolver` set, hands that link to each enabled `CAP_RESOLVE` provider in
turn until one returns something playable. Neither provider knows the other
exists.

Item ids are **opaque**. Whatever a provider needs to identify an item again;
EVO never parses, splits or constructs one. That is the difference from
`BrowserEntry::fullPath`, which is a filesystem path the browser manipulates
freely — a remote item has no path.

---

## 5. The provider screen and the test server

`ui_kit/src/evo_provider_host.cpp` is the provider host: it keeps the catalog rows,
the cursor (an index into the 8-column kit grid, plus the setup card), the folder
stack and the artwork requests, and hands a `evo_hui_provider_params_t` to the kit
every frame. The look is picked from the provider's `ui_embedded` name or id:
`mediaserver` (Emby, Jellyfin, Plex, Stremio, Nuvio), `iptv` (the LIVETV variant:
setup cards, channel grid, detail actions), `xtream`, and a plain grid for every other
provider (plugin sources such as Internet Radio). Artwork arrives through
`ui_kit/src/evo_provider_art.cpp` into the kit's texture store
(`ui_kit/src/evo_ui_textures.cpp`), cached under `/data/evoplayer/providers/<id>/`
(every path through `evo_bundle_path()`, which refuses anything that could leave the
directory).

Render the provider screens on the host with `./tools/hui_preview.sh` (fixtures
`shelves*`, `livetv`, `xtream`, `provider_folder`).

### The test server

```bash
./tools/provider-server.sh            # runs on the HOST, not in the container
```

It generates a test playlist and an XMLTV file with live now/next windows, prints the
LAN URL and the `iptv.conf` to paste, and serves them.

It must not run in the dev container: per
[networking.md](../console/networking.md) the PS5 cannot reach a
listener inside the container on Windows bridge networking, so the server would
be invisible to the console even though `curl` from inside the container works.
The script refuses to start if it detects `/.dockerenv`.

---

## 6. Playback

A provider item reaches the player through `PlaybackSource`, not a path string:

```c
struct PlaybackSource {
    std::string url;       // what avformat opens; may carry a token
    std::string title;     // what the OSD shows
    std::string provider;  // "" for a local file
    std::string item_id;   // opaque; "" for a local file
    bool is_live;
};
```

A bare path was enough while every source was a file on the USB stick: the
filename was the identity, the title and the thing FFmpeg opened, all at once. A
provider item is none of those.

- **The OSD shows `title`.** Deriving one from the URL is the root cause of #9 —
  `cleanMediaTitle` takes the last path component, which is right for
  `/mnt/usb0/Movie.2019.mkv` and wrong for
  `http://host/emby/Videos/abc/stream?api_key=…`.
- **The URL is never persisted.** Recent, Favorites and the resume file store
  `evo://<provider>/<item_id>` — tokenless, and still exactly what `resolve()`
  takes. A signed URL that has expired is both a leak and useless.
- **`current_media_path` stays empty for a provider source.** It is read by the
  subtitle sidecar scan, the demuxer and the favourites toggle, all of which
  expect a filesystem path.
- **Live streams are marked, not discovered.** `is_live` comes from the
  provider's catalog or from the resolved choice. The OSD, the resume store and
  the seek path all assume a seekable file; a seek that fails is not a usable
  way to find out.
- **`report_progress` is pumped from `saveResumePosition()`**, rate-limited to
  roughly every ten seconds, with `PLAY_START` on open and `PLAY_STOP` on stop.

Both local and network opens go through `evo_stream_io_open()` (`media/src/
evo_stream_io.c`), which is where `reconnect`, `reconnect_streamed` and
`timeout` live. It had no callers at all before #90 — every open went straight
to `avformat_open_input`, so none of those options had ever been applied.

### The stream picker

A channel resolves to a list of `evo_stream_choice_t`: the URL the playlist gave,
and, for a `.m3u8` or `.ts` address, the same address with the other extension
(a guess, derived in `provider_iptv.c`). Left to itself EVO plays the first and,
if it does not open, tries the next.

With **Settings → Interface & Storage → ASK WHICH LIVE STREAM** on (the default),
`ProviderHostScreen` does not decide. After the channel resolves it reads the
HLS master playlist behind the listed URL (`evo_hls_variants_fetch`, an async GET
through `evo_net`, bounded to 8 s) and opens a list:

| Row | Where it comes from | Badge |
|---|---|---|
| the URL as listed | the provider's first choice | `LISTED` |
| each quality variant, best first, up to six | `#EXT-X-STREAM-INF`: resolution, bitrate, codecs | `HLS` |
| the `.ts` / `.m3u8` swap | the provider's other choices | `GUESS` |

EVO plays only the row chosen. If it does not open, the toast says so and the
list comes back with the cursor on it; nothing else is tried behind the user's
back. A channel with one stream and nothing behind it (no HLS master, no
alternative) has nothing to choose, so it plays directly. With the setting off
none of this runs and a channel behaves as it always did, automatic fallback
included.

The choice is read when the channel is opened, not when the reply lands. The
list is the generic list document, so it needs no markup of its own; the rows
are filled by `ProviderHostScreen::renderStreamPicker`. The parser and the
relative-URL join in `evo_hls_variants.c` are pure and are tested on the host by
`tools/hls_host.sh`.

The list opens **at once** with the rows it already knows (the listed URL and any
guess), and says "reading the available qualities…" in its subtitle; the variants
are inserted when the read lands, and the cursor moves with the rows. If the read
fails (an HTTP 403 on a signed channel, a timeout) the subtitle says "qualities
unavailable" and the list keeps the listed URL and the guess. `evo_net` does not
send per-stream headers (#92), so a server that refuses an unknown User-Agent
refuses this read too.

### Quality inside the player

The picker above depends on one fetch succeeding, so the player has a second,
independent way to choose: **R2 → QUALITY & AUDIO**. When the open stream has more
than one video variant (an HLS master exposes each as its own video stream) the
list starts with an AUTO row and one row per variant, best first, with resolution,
codec, bitrate and frame rate, then the audio tracks. The variants come from the
stream itself once it is open, so nothing has to be fetched. Choosing one
re-opens the stream at the current position (`switchVideoVariant`, as
`switchAudioTrack` does for audio) with that video stream pinned; the audio comes
from the same variant's program, so the two stay one encode. AUTO drops the pin.
The pin belongs to the URL it was made on and outlives an audio switch, but not a
different channel. The control hint beside R2 shows the playing quality
(`720p`, or `720p AUTO`).

A reopen keeps the provider's title, identity and live flag. It used to rebuild a
bare-URL source, so an audio switch (and `replay()`) on a provider stream dropped
the title back to the URL - the #9 defect again.

---

## 7. Home layout and protocol notes

Per-service protocol details (Emby and Jellyfin endpoints, Stremio, IPTV, Xtream, Plex) are in
[media-servers.md](media-servers.md).

### Home layout: shelves for every provider

Every provider with a catalog opens on the same shelves screen
(`ui_kit/src/evo_hui_provider.cpp`, data and focus in
`ui_kit/src/evo_provider_host.cpp`). A provider only changes the rows:
each folder in its root becomes a shelf of up to 24 cards, with a "See all"
card when there is more, and the rest of the folders gather in a closing "More"
shelf. Poster cards and channel cards (logo on a plate, LIVE pill, now line)
share one card size. A root that is not a list of folders (a flat playlist)
falls back to the plain level. Mapping:

| Provider | Shelf | Card |
|---|---|---|
| Emby / Jellyfin | Continue Watching, Next Up, Recently Added, Favourites, one per library | poster |
| Stremio addons / Nuvio | one per addon catalog (`c:` ids); two with one name get " - Movies" / " - Series" | poster |
| Plex | one per library, found by opening each server first | poster |
| IPTV | one per channel group, plus Favourites and Languages | channel |
| Xtream | Live, Movies, Series | category |

"See all" and folder levels use the same card, 8 across and 2 rows a page
(`EVO_PROVIDER_COLS`, `EVO_PROVIDER_PAGE_SIZE`), with the focused card's title
(or the channel's now/next) at the top right. The focused card's `backdrop_url`
and `logo_url` are fetched after the cursor has rested and drawn behind the
shelves. Triangle opens the item menu when the provider has `item_action` or
`panel`; Stremio and Nuvio offer Details & cast built from the title's meta
reply (`panel` hook, kind "details").

### Movie and show detail page (#221)

Cross on an item the provider marks `evo_provider_item_t::detail` (1 a movie, 2 a TV
show) opens a page instead of playing: poster, PLAY and RESTART on the left, then
Overview / Cast / Details tabs (Episodes for a show). Only providers with a `panel`
hook use it, so IPTV still plays straight away. What the page reads:

- **Item fields** (already in the list reply): `overview`, `rating`, `cert`, `facts`
  (year, runtime, genres), `art_url`, `resume_pos_sec`.
- **Cast:** the `panel` hook, kind "details". Person rows carry `group = "cast"`, `title` =
  name, `detail` = role (empty when unknown), `art_url` = headshot (empty on Xtream and
  on addons that send names only; the page draws a letter in a circle).
- **Details tab** (replaced a Versions tab that re-ran the stream lookup and came back
  empty when no stream addon answered): the non-cast rows of the same "details" reply
  (Rating, Genres, Director, Studio, Tagline), shown as label / value. No extra request.
- **Play / Restart:** the selection a card press queues, with `skip_prompt` set, so
  ProviderHostScreen does not ask Continue / Restart / Cancel again. Restart is only
  offered when the Resume playback setting is on and a position is saved.
- **Show:** one EPISODES button (and the Episodes tab's row) opens the show's folder
  exactly as the card press did.

---

## 8. Known gaps

- Credentials in `/data/evoplayer` are plaintext.
- Live TV search and recordings (#179), per-stream headers (#92) and a malformed playlist
  entry failing the whole playlist (#180) are open; see [../planning/roadmap.md](../planning/roadmap.md).

## 9. See also

- [media-servers.md](media-servers.md): each provider
- [web-ui.md](web-ui.md): the system-browser fallback
- [../ui/hui-kit.md](../ui/hui-kit.md): the kit that draws the shelves
- [../console/networking.md](../console/networking.md): why the test server runs on the host
- [../build/building.md](../build/building.md): FFmpeg profiles
