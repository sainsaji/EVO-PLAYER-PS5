# EVO Player

**A native media player for jailbroken PS5.** Video from USB, network shares, Live TV and media servers, decoded on the console's own hardware at up to 4K HDR, with an interface drawn straight on the GPU and built for the DualSense.

**[Download the latest release](https://github.com/sainsaji/EVO-PLAYER-PS5/releases/latest)** · **[Install from ProsperoStore](https://github.com/blackbearreloaded/ProsperoStore)** · **[Guides (wiki)](https://github.com/sainsaji/EVO-PLAYER-PS5/wiki)** · **[Discord](https://discord.gg/47Nc8WtXh)**

![EVO Player playing Tears of Steel with English subtitles, AI upscaling and Deep Blacks on, captured on a PS5](docs/images/player.png)

<sub>Captured on a PS5. Film: <i>Tears of Steel</i> © Blender Foundation, <a href="https://mango.blender.org">mango.blender.org</a>, CC BY 3.0.</sub>

## What's New in v0.14.0

- **Plex works again (#222):** sign in at plex.tv/link and EVO finds your server on your home network, even with Remote Access off. Guide: [Set up a local Plex server](https://github.com/sainsaji/EVO-PLAYER-PS5/wiki/Local-Plex-Server).
- **Download subtitles from the web (#290):** SubDL, and OpenSubtitles with your own key, from the subtitle picker; saved next to the movie.
- **Auto play next (#267):** the next file in the folder plays when one ends.
- **AI NETWORK = LIVE ACTION (#123):** FSRCNNX upscaling for films and TV (thanks @Andrea17982).
- **No more freeze when opening a file (#215):** an Opening spinner, and Circle cancels.
- **Better passthrough (#247, #251):** TrueHD and DTS-HD MA reach the receiver whole and keep going after a damaged frame (thanks @Arrdee81).
- **Rename network servers, audio delay on the player bar, no VRR flicker in dark scenes, AVI and picture-subtitle fixes**, a smoother Home and faster provider browsing (thanks @Andrea17982). Options on a Home tile removes it (thanks @jet2230).
- **Known issue (#295):** media servers get your position when you stop, not while a video plays.

Every release: [CHANGELOG.md](CHANGELOG.md).

## Features

<table>
  <tr>
    <td width="33%" valign="top"><img src="docs/images/mediainfo.png" alt="Media Info for a 4K HDR10 HEVC clip on the hardware decoder"><br><b>4K HDR & Dolby Vision</b><br><sub>H.264, HEVC and VP9 on the PS5 hardware decoder, HDR10, HLG and Dolby Vision 5, AV1 in software.</sub></td>
    <td width="33%" valign="top"><img src="docs/images/launch.png" alt="Home: Continue Watching, Jump back in and the library"><br><b>Home that knows you</b><br><sub>Continue Watching, recent files and art from every source, one tile away.</sub></td>
    <td width="33%" valign="top"><img src="docs/images/providers.png" alt="Providers hub"><br><b>Media servers</b><br><sub>Jellyfin, Emby, Plex, Stremio and Nuvio in EVO's own screens. Sign in with a code.</sub></td>
  </tr>
  <tr>
    <td width="33%" valign="top"><img src="docs/images/iptv.png" alt="Live TV channel guide and EPG"><br><b>Live TV</b><br><sub>M3U and Xtream, a NOW/NEXT guide, channel logos and quick search.</sub></td>
    <td width="33%" valign="top"><img src="docs/images/network.png" alt="Network Storage: SMB and FTP servers"><br><b>USB, NTFS, SMB & FTP</b><br><sub>exFAT, FAT32 and NTFS drives, internal storage and network shares.</sub></td>
    <td width="33%" valign="top"><img src="docs/images/picker.png" alt="Subtitle track picker with Auto-Sync"><br><b>Subtitles</b><br><sub>Download from SubDL or OpenSubtitles, auto-sync, two lines at once, your own style.</sub></td>
  </tr>
  <tr>
    <td width="33%" valign="top"><img src="docs/images/chapters.png" alt="Chapter list"><br><b>Chapters & Skip intro</b><br><sub>Chapter list, Skip intro and credits, Next episode and Auto play next.</sub></td>
    <td width="33%" valign="top"><img src="docs/images/surround.png" alt="Surround Sound Studio"><br><b>Surround sound</b><br><sub>5.1 and 7.1 PCM, AC-3, TrueHD and DTS-HD MA passthrough, upmix stereo to 4.0.</sub></td>
    <td width="33%" valign="top"><img src="docs/images/settings.png" alt="Settings with a preview for each row"><br><b>AI upscaling</b><br><sub>FSR 1 Sharp, Anime4K and FSRCNNX for live action, live on the PS5 GPU.</sub></td>
  </tr>
  <tr>
    <td width="33%" valign="top"><img src="docs/images/resume.png" alt="The resume prompt on a Jellyfin episode: Continue, Restart or Cancel"><br><b>Resume</b><br><sub>Continue or restart where you stopped, on files and media servers.</sub></td>
    <td width="33%" valign="top"><img src="docs/images/stats.png" alt="Playback diagnostics panel"><br><b>Diagnostics</b><br><sub>Decode rate, dropped frames, A/V sync and memory, live over the video.</sub></td>
    <td width="33%" valign="top"><img src="docs/images/browse.png" alt="Browsing a folder"><br><b>File manager</b><br><sub>Copy, move, rename and delete, folder filters and favourites.</sub></td>
  </tr>
</table>

<details>
<summary><b>Supported video and audio codecs</b></summary>

#### Video Codecs

| Codec | Decoder | Up to | Verified |
|---|---|---|---|
| **HEVC / H.265 Main (8-bit)** | hardware (`sceVideodec2`) | 4K 60fps, real time | yes |
| **HEVC Main 10 (HDR10 & HLG)** | hardware (`sceVideodec2`) | 4K 60fps, real time | yes |
| **Dolby Vision Profile 5** | hardware + GPU tonemap | 4K 60fps, real time | yes |
| **H.264 / AVC High** | hardware (`sceVideodec2`) | 4K 30fps / 1080p 60fps | yes |
| **VP9 Profile 0 & Profile 2** | hardware (`sceVideodec2`) | 4K (Profile 0) / 1080p (Profile 2) | yes |
| **AV1 (10-bit)** | software (libdav1d) | 4K, real time | yes |
| **MPEG-2, MPEG-4 Part 2, VC-1** | software | 1080p | yes |

#### Audio Codecs & Surround Output

Multichannel sources decode to discrete **Linear PCM 5.1 & 7.1** over HDMI, or fold down cleanly to stereo for headphones and TV speakers.

| Codec | Decoder | Channels | Verified |
|---|---|---|---|
| **Linear PCM** | hardware / passthrough | 2.0, 5.1, 7.1 discrete | yes |
| **Dolby TrueHD** | software decode | 5.1, 7.1 | yes |
| **Dolby Digital (AC-3) & E-AC-3** | software decode | 5.1, 7.1 (Atmos bed) | yes |
| **DTS-HD Master Audio & DTS core** | software decode | 5.1, 7.1 | yes |
| **DTS:X (bed)** | software decode | 7.1.4 | yes |
| **FLAC & ALAC** | software decode | Up to 192 kHz / 24-bit (5.1, 7.1) | yes |
| **AAC / AAC-LATM / MP3 / Opus** | software decode | Stereo & multichannel | yes |

</details>

## Install

You need a jailbroken PS5 on firmware **13.60 or below** with **ShadowMountPlus**.

- **Easiest:** install and update EVO from the console with **[ProsperoStore](https://github.com/blackbearreloaded/ProsperoStore)**.
- **Manual:** download **`PPSA99039.ffpfsc`** from the **[latest release](https://github.com/sainsaji/EVO-PLAYER-PS5/releases/latest)**, copy it to `/data/homebrew/` over FTP, and launch **EVO Player** from the **Games** row.
- **Updates:** Settings → System & Diagnostics → **Software Update** downloads and checks the new version for you.

> [!IMPORTANT]
> **Close EVO before you install a new version** with **QUIT EVO** (side menu or Settings → System & Diagnostics). Replacing the image under a running EVO, or launching it twice, can crash the console.

Setting up Jellyfin, Emby, Plex, network shares, casting or the phone remote? See the **[wiki guides](https://github.com/sainsaji/EVO-PLAYER-PS5/wiki)**.

<details>
<summary><b>Controller reference</b></summary>

| Button | In Menus & File Browser | During Playback | On-Screen Keyboard |
|---|---|---|---|
| **CROSS ✕** | Select / Open | Play / Pause | Type character |
| **CIRCLE ○** | Back | Stop playback (with prompt) | Cancel |
| **TRIANGLE △** | Toggle favourite / Web view / Remove network server | **Skip intro / credits** while the button shows, otherwise cycle Aspect Ratio (Fit / Fill / Stretch) | Space |
| **SQUARE □** | File details / Provider settings | Media Info (Codec, Resolution, Decoder) | Backspace |
| **OPTIONS** | File operations (Copy, Move, Rename, Delete) / Server options (Edit, Remove) | Playback settings menu | Done |
| **D-Pad / Left Stick** | Move focus, hold to scroll | Scrub seek bar (hold for high-speed) | Move between keys (up from the top row: the clear X) |
| **LEFT** | Open navigation rail | — | — |
| **UP** | Instant folder filter chips | Toggle OSD overlay | — |
| **DOWN** | — | Open subtitle track picker | — |
| **L1 / R1** | Page up / Page down | Previous / next chapter (±30 s without chapters) | Move the text cursor left / right |
| **L2 / R2** | Jump alphabetically (A–Z) | **L2:** Subtitle sync ±50ms<br>**R2:** Live stream quality & audio picker | **L2:** Shift (press again: Caps Lock)<br>**R2:** Done |
| **Trackpad Swipe** | — | Live subtitle sync offset nudge | — |
| **L3 / R3** | Take screenshot (to `/mnt/usb0`, or `/data/evoplayer` with no stick) | **L3:** screenshot<br>**R3:** chapter list (a file with chapters) | — |

</details>

## Build from source

EVO builds in a pinned Docker toolchain. Start at **[docs/build/building.md](docs/build/building.md)**; all developer docs are indexed in **[docs/README.md](docs/README.md)**. To contribute, read **[CONTRIBUTING.md](CONTRIBUTING.md)** first.

```bash
git clone --recursive https://github.com/sainsaji/EVO-PLAYER-PS5 && cd EVO-PLAYER-PS5
docker compose build
docker compose run --rm ps5-dev ./scripts/package-app.sh --ffpfsc
```

## Credits & License

EVO Player is licensed under **GPL-3.0-or-later** (see [COPYRIGHT.md](COPYRIGHT.md)). The initial idea came from [ProsperoPlayer](https://github.com/KINGDKAK/ProsperoPlayer) by KINGDKAK; thank you.

If EVO helps your project, a credit mention would be great: a request, not a licence condition ([details](COPYRIGHT.md#credit-is-appreciated)).

- [ps5-payload-dev](https://github.com/ps5-payload-dev) (John Törnblom) — SDK and toolchain
- [KINGDKAK](https://github.com/KINGDKAK) — ProsperoPlayer
- [zecoxao/sce_symbols](https://github.com/zecoxao/sce_symbols) — NID symbol database
- [BlackBearReloaded](https://github.com/blackbearreloaded) — [ps5-homebrew-ui](https://github.com/blackbearreloaded/ps5-homebrew-ui), the UI kit EVO's interface is built on
- [mihawk-99](https://github.com/mihawk-99) — [PS5_VulkanTemplate](https://github.com/mihawk-99/PS5_VulkanTemplate), whose [1 GiB flexible-memory change](https://github.com/mihawk-99/PS5_VulkanTemplate/commit/04aa411deb9d9d12b40cc2afb479a328394da4ca) EVO's app module uses
- PS5 developers **Philow**, **sword** and **0xManuel** — for their help and research

*EVO Player is independent homebrew software and is not affiliated with, endorsed by, or associated with Sony Interactive Entertainment. All PlayStation trademarks belong to their respective owners.*
