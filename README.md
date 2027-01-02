# GTA6 Local Radio Mod

A local custom radio mod for GTA VI (Xbox Series v1.0.2.1 running on Windows via **VODKA**, **Larp**, **Larp More Better (LMB)**, **Anachronic**, **LarpCity**, **VIctory**, **Vesper**, **YOTIKZ**, **CNF 2.0**, **VISE**, and other compatible `larp`-based runners). Put your own music folders in `stations/` and they show up as separate stations on the in-game radio wheel.

![In-game GTA VI radio wheel showing custom station, live album cover art, track title/artist, and volume bar](assets/screenshot.jpg)

Downloads:
- [Install-Local-Radio.cmd](https://github.com/hech765/GTA6-Local-Radio-Mod/releases/latest/download/Install-Local-Radio.cmd) (1-click installer)
- [GTA6-Local-Radio.zip](https://github.com/hech765/GTA6-Local-Radio-Mod/releases/latest/download/GTA6-Local-Radio.zip)
- [All releases](https://github.com/hech765/GTA6-Local-Radio-Mod/releases)

## What it does

Each subfolder you put inside `stations/` becomes its own station on the radio wheel (up to 32 stations). Audio is fed into the game's WavePlayer mixer at 48 kHz stereo, so it comes from car speakers, muffles behind doors, fades with distance, and uses the normal radio volume setting.

Supports `.mp3`, `.flac`, `.wav`, `.ogg`, `.m4a`, `.aac`, `.wma`, and `.opus`. Reads track title/artist tags (falls back to filename), displays each track's embedded or per-track album cover live on the radio wheel (`album_art = true`, with album-folder `cover.jpg`/`folder.jpg` fallback), normalizes loudness to around -14 LUFS to match built-in stations, and lets you drop an `icon.png` in each station folder as the station's default wheel icon. Syncs tracks directly from **Spotify**, **Apple Music**, **YouTube / YouTube Music**, **Deezer**, **Tidal**, **Qobuz**, and **Plex Media Server** via `links.txt` **out of the box with zero backend server, zero API keys, and zero cookies** (and also auto-upgrades to [Sabrina Listens](https://github.com/hech765/sabrina-listens) if you run one). Local-only stations stay completely offline with zero network overhead, no extra DLLs, and the decoder thread sleeps when you aren't tuned to a custom station.

## Compatibility & Supported Runners

`local_radio.asi` locates the mapped **GTA VI Xbox Series v1.0.2.1** (`game_scarlett_master.exe`) image dynamically by code signature rather than by runner name, so it works across any runner that runs the `1.0.2.1` build and loads `.asi` plugins:

- **VODKA** (`mods/`)
- **Larp / Larp More Better (LMB)** (`mods/`)
- **Anachronic** (`mods/`)
- **LarpCity** (`mods/`)
- **VIctory / Vesper / YOTIKZ / Foxhound / Darner / OceanDrive** (`mods/`)
- **CNF 2.0** (`bin\plugins\`, needs [VISE](https://github.com/letilav0/VISE) 1.3.0 or newer)
- **VISE** (`plugins/`)

`Install-Local-Radio.cmd` automatically detects all of these runner folders (plus generic ASI-loader `mods/` folders) and picks `mods/` or `plugins/` accordingly.

## Install

### Installer
1. Close the game.
2. Run `Install-Local-Radio.cmd`, pick `[1] Install / Update`, and choose your runner folder (where `vodka.exe`, `larp.exe`, `anachronic.exe`, `cnf.exe`, `lmb.toml`, etc. is).
3. When prompted to enable zero-server streaming links, press `Y` — it automatically installs the fast one-folder `yt-dlp`, creates `stations/Streaming Radio/links.txt`, and offers to open `links.txt` right in Notepad so you can paste Spotify / Apple Music / YouTube / Deezer / Tidal / Qobuz / Plex links immediately.
   - Use **`[2] Add New Radio Station`** anytime to create extra stations in one click.
   - Use **`[5] Pre-Sync links.txt now`** to download tracks and pre-warm loudness data before launching GTA VI.
   - Use **`[7] Diagnostics / Health Check`** to verify your setup, check `links.txt`, and inspect logs if anything isn't playing.
4. Or drop local music files into subfolders inside `stations/` (via `[4] Open Stations Folder`):

```text
stations/
  Synthwave FM/
    icon.png        (optional)
    station.ini     (optional: name=, shuffle=, volume=, radio_clock=, pause_with_radio=, order=)
    links.txt       (optional: Spotify / Apple / YouTube / Deezer / Tidal / Qobuz / Plex URLs)
    track1.mp3
    track2.flac
  Hip-Hop/
    song.m4a
```

5. Launch the game and open the radio wheel.

If your music is already somewhere else on disk, run the game once so `local_radio.ini` gets created next to `local_radio.asi`, then change `stations_dir` to that folder path.

### CNF 2.0
1. Install [VISE](https://github.com/letilav0/VISE/releases/latest) 1.3.0 or newer into CNF's `bin` folder (the one with `cnf.exe`). CNF doesn't load `.asi` mods by itself.
2. **Windows:** run `Install-Local-Radio.cmd` and choose your CNF folder. The mod goes into `bin\plugins\`.
3. **Linux:** put `local_radio.asi` in `bin/plugins/` and your music in `bin/plugins/stations/<StationName>/`. Proton must load VISE's `xinput1_4.dll`, so add this line to `proton.sh`, just above `cd "$here/bin"`:
   ```bash
   export WINEDLLOVERRIDES="${WINEDLLOVERRIDES:+$WINEDLLOVERRIDES;}xinput1_4=n,b"
   ```
   For streaming links, extract the official [`yt-dlp_win.zip`](https://github.com/yt-dlp/yt-dlp/releases/latest) into `bin/plugins/tools/yt-dlp/`.

### Manual
Grab `local_radio.asi` from Releases and drop it into your runner's `mods/` folder (or `plugins/` if you use VISE). Create a `stations/` folder next to it and add your station subfolders.

## Streaming Links (Spotify, Apple Music, YouTube / YT Music, Deezer, Tidal, Qobuz & Plex)

**Works out of the box with ZERO backend server, ZERO API keys, and ZERO cookies!**

Drop a `links.txt` file inside any `stations/<StationName>/` folder with track, album, or playlist URLs (one URL per line; blank lines and `#` comments are ignored):

```text
# stations/Vice Vibes/links.txt
https://open.spotify.com/playlist/37i9dQZF1DXdLEN7aqioXM
https://music.apple.com/us/album/example/123456789
https://music.youtube.com/playlist?list=RDCLAK5uy_example
https://www.deezer.com/us/playlist/example-id
https://tidal.com/browse/playlist/example-id
https://open.qobuz.com/track/12345678
plex://playlist/42
```

### How Direct Mode works (zero-server default)
1. **1-click setup (one-folder `yt-dlp` — zero temp-unpacking lag):** `Install-Local-Radio.cmd` automatically downloads and extracts the official one-folder `yt-dlp_win.zip` into `mods/tools/yt-dlp/` (or `plugins/tools/yt-dlp/` on VISE) during `[1] Install / Update` — or anytime later via `[6] Install / Update yt-dlp`. Because it's unpacked once instead of using the single-file PyInstaller `.exe`, there is **zero `%TEMP%\_MEI` unpacking** and **zero Windows Defender scan spikes** while playing. **No `ffmpeg`, no Python, no backend server, no API keys, and no browser cookies are required.**
2. **Batched URL resolution + native C++ WinHTTP downloads:** Instead of spawning `yt-dlp` 50 times for a 50-track playlist, `local_radio.asi` resolves signed audio stream URLs in batches (first 2 tracks immediately for fast stream-first playback, then batches of 10) and downloads the native `.m4a` / `.mp3` / `.opus` streams directly inside C++ WinHTTP at **< 0.2% CPU** (with automatic per-track fallback if a URL ever needs `yt-dlp` directly). Want **0.0% in-game sync CPU**? Run **`[5] Pre-Sync links.txt now`** in `Install-Local-Radio.cmd` before launching GTA VI!
3. **Accurate studio-track matching:** Public metadata resolvers read tracklists, durations, and artwork directly from Spotify, Apple Music, YouTube / YouTube Music, Deezer, Tidal, and Qobuz links. For each song, the mod checks **Odesli** for an exact cross-platform YouTube Music match first, and otherwise queries **YouTube Music InnerTube** and runs **`TrackMatcher` studio-version scoring** (weighting title, artist, duration, and Official/Topic channels while rejecting `live`, `remix`, `slowed`, `reverb`, `nightcore`, `cover`, and `1 hour` / ambient loops).
4. **Direct Plex Media Server streaming (no `yt-dlp` needed):** Set `plex_url` (e.g. `http://192.168.1.50:32400`) and `plex_token` under `[streaming]` in `local_radio.ini`, then paste `plex://playlist/<id>`, `plex://album/<id>`, `plex://artist/<id>`, `plex://track/<id>`, direct Plex server URLs, or `app.plex.tv` links into `links.txt`. The mod pulls your original lossless `.flac` / `.mp3` / `.m4a` / `.wav` / `.opus` files and cover artwork directly from your Plex server via HTTP with zero transcoding and zero `yt-dlp` needed.
5. **Per-track album art:** Each synced track caches its album cover alongside it (`<Artist> - <Title>.jpg`) so every song displays its exact artwork live on the GTA VI radio wheel (plus playlist/album artwork as the station's default icon when no `icon.png` is present).

### Playback, offline cache & optional Sabrina Listens backend
- **Modes (`mode` in `local_radio.ini`):**
  - `mode = auto` *(default)*: automatically uses a running [Sabrina Listens](https://github.com/hech765/sabrina-listens) backend on `backend_url` if reachable, and seamlessly falls back to built-in **Direct Mode** when no backend is running.
  - `mode = direct`: always uses built-in zero-server Direct Mode (skips checking `backend_url`).
  - `mode = sabrina`: uses only the Sabrina Listens backend (for local/hosted server-side FLAC/transcoding).
- **Stream-first playback, instant skips & actionable wheel errors:** Stations with `links.txt` appear on the radio wheel immediately (displaying `Syncing stream...` until the first track arrives — or a clear error like `Playlist private or invalid` / `yt-dlp.exe missing` if sync fails). Tracks download into `stations/<StationName>/stream_cache/` so playback starts as soon as the first song lands, `.sabrina_synced.tsv` caches synced tracks for offline play, background idle prefetching warms the next track's album art + LUFS loudness for instant skips, and a ~12 ms anti-click fade ramp smooths every skip, seek, pause, and station switch.
- **Pause through the in-game radio:** Because tracks stream straight into GTA VI's native radio engine with zero external Spotify/music app needed, turning the car radio **OFF** in the wheel pauses streaming playlist stations (`links.txt`) at the exact second, and turning it back **ON** resumes cleanly from that exact second. Opening the **Map / Pause Menu** automatically freezes playback clocks and hides the HUD so glancing at the map never desyncs or skips tracks.
  - Local-only folders still behave like live broadcast radio (`radio_clock = true`) by default, while `links.txt` stations default to pause-on-radio-off (`radio_clock = false`).
  - Override globally in `local_radio.ini` (`[general]`) or per station in `station.ini` with `radio_clock = true/false` — or its inverse alias `pause_with_radio = true/false` (setting `pause_with_radio = true` is equivalent to `radio_clock = false`).
- **Zero overhead when unused:** If no station has a `links.txt` (or `enabled = false`), no background sync thread is started and `winhttp.dll` is never loaded.
- **Configuration (`local_radio.ini`):**

```ini
[streaming]
enabled = true
mode = auto           # auto (Sabrina if running, else built-in Direct Mode), direct, or sabrina
ytdlp_path =          # optional explicit path to yt-dlp.exe (auto-detects mods/tools/yt-dlp.exe or PATH)
plex_url =            # optional Plex Media Server URL (e.g. http://192.168.1.50:32400)
plex_token =          # optional X-Plex-Token for Plex links (pulls original FLAC/MP3/M4A directly)
backend_url = http://127.0.0.1:8000
format = mp3          # mp3, flac, m4a, aac, original (Sabrina backend)
quality = 320         # 320, 256, or 192 (Sabrina backend mp3)
max_tracks_per_link = 50
session_id =          # optional X-Chords-Session (Sabrina backend; auto-generated if empty)
```

Press `F9` in-game after editing `links.txt` to trigger a live resync without restarting.

## Radio Wheel Ordering

By default (`wheel_order = alphabetical` under `[general]` in `local_radio.ini`), your custom stations are inserted **alphabetically (A→Z)** alongside GTA VI's built-in stations on the radio wheel instead of all clustering next to VCRR:

```ini
[general]
# alphabetical (default), first, last, or default
wheel_order = alphabetical
```

You can also pin any individual station to an exact 1-based slot on the wheel by adding `order = 1` (or `order = 2`, etc.) to that station's `station.ini`.

## Controls

All bindings can be changed in `local_radio.ini`. When you open the radio wheel on a custom station, a frameless native-style **song progress bar** (`M:SS` elapsed / total) and **volume bar** appear directly underneath the radio wheel (`show_hud = true`, adjustable with `hud_x` / `hud_y`). Adjusting volume while driving displays only the minimal single-row volume bar, and the overlay stays hidden automatically on the **weapon selection wheel** (while driving) and in the **Map / Pause Menu**.

- Next / previous song: `End` / `Home` (controller: hold D-pad Left + `B` / `X`)
- Play / pause: `Pause` (controller: hold D-pad Left + `RS`)
- Volume up / down: `=` / `-` (or Numpad `+` / `-`) — tap or hold to slide smoothly, even while hovering a custom station with radio OFF (controller: hold D-pad Left + `Y` / `LS`)
- Rescan folders without restarting: `F9`

## Troubleshooting

- Run **`[7] Diagnostics / Health Check`** in `Install-Local-Radio.cmd` to inspect your `.asi`, `yt-dlp`, `local_radio.ini`, every station's track count & `links.txt` syntax, and recent errors from `local_radio.log`.
- **Playlists must be Public (or Unlisted):** Private playlists and YouTube Music *Liked Music* (`list=LM`) can't be read without login — the radio wheel will display `Playlist private or invalid` if a link can't be read.
- **Zero-lag playlist sync:** Run **`[5] Pre-Sync links.txt now`** before launching GTA VI so tracks and LUFS loudness data are already cached before you start driving.

## Performance & Footprint

Designed to have effectively **zero FPS impact** compared to running the unmodded game:

- **GPU / Render:** No raw D3D12/Present hooks (never conflicts with DLSS or Frame Generation). On **VISE** (`enable_overlay = true`), the progress & volume bars draw right inside the game frame via VISE's native UI bridge (so Game Bar, ShadowPlay, and OBS Game Capture record them cleanly). On **VODKA / Larp / LMB / Anachronic**, the frameless overlay runs Per-Monitor HiDPI-aware (1:1 crisp rendering on 1440p/1600p/4K displays) and stays hidden (`SW_HIDE`, 0% GPU) during gameplay until the radio wheel opens or volume changes.
- **CPU:** ~0% when idle (decoder and prefetch threads sleep on condition variables, HUD sleeps when hidden, and disconnected controllers aren't polled every frame), and < 0.2% on modern CPUs while actively decoding at below-normal thread priority. The audio mixer hook is lock-free with zero allocations or syscalls, with a ~12 ms click-free fade ramp on skips, pauses, and station switches.
- **Memory & VRAM:** ~5–12 MB RAM total (~2.9 MB `.asi`, 256 KB lock-free ring buffer, 256 KB per station icon + 1 prefetched next-track cover, and a lazily allocated, capped 8 MB 32-slot LRU album cover pool).

## Building

Written in C++20 (x86_64) using `miniaudio`, `stb_vorbis`, `stb_image`, and Windows Media Foundation. Statically linked into a single `.asi` so it only imports standard Windows DLLs.

Build with MSYS2 `mingw64` (`C:\msys64\mingw64\bin\g++.exe`):

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Package
```

## License

MIT. See [LICENSE](LICENSE). Not affiliated with Rockstar Games or Take-Two Interactive.
