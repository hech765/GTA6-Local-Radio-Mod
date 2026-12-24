# GTA6 Local Radio Mod

A local custom radio mod for GTA VI (Xbox Series v1.0.2.1 running on Windows via **VODKA**, **Larp**, **Larp More Better (LMB)**, **LarpCity**, **VIctory**, **Vesper**, **YOTIKZ**, **VISE**, and other compatible `larp`-based runners). Put your own music folders in `stations/` and they show up as separate stations on the in-game radio wheel.

![In-game GTA VI radio wheel showing custom station, live album cover art, track title/artist, and volume bar](assets/screenshot.jpg)

Downloads:
- [Install-Local-Radio.cmd](https://github.com/hech765/GTA6-Local-Radio-Mod/releases/latest/download/Install-Local-Radio.cmd) (1-click installer)
- [GTA6-Local-Radio.zip](https://github.com/hech765/GTA6-Local-Radio-Mod/releases/latest/download/GTA6-Local-Radio.zip)
- [All releases](https://github.com/hech765/GTA6-Local-Radio-Mod/releases)

## What it does

Each subfolder you put inside `stations/` becomes its own station on the radio wheel (up to 32 stations). Audio is fed into the game's WavePlayer mixer at 48 kHz stereo, so it comes from car speakers, muffles behind doors, fades with distance, and uses the normal radio volume setting.

Supports `.mp3`, `.flac`, `.wav`, `.ogg`, `.m4a`, `.aac`, `.wma`, and `.opus`. Reads track title/artist tags (falls back to filename), displays each track's embedded album cover live on the radio wheel (`album_art = true`, with album-folder `cover.jpg`/`folder.jpg` fallback), normalizes loudness to around -14 LUFS to match built-in stations, and lets you drop an `icon.png` in each station folder as the station's default wheel icon. Optionally syncs tracks directly from **Spotify**, **Apple Music**, **YouTube / YouTube Music**, **Deezer**, and **Tidal** links via `links.txt` + [Sabrina Listens](https://github.com/hech765/sabrina-listens). Local-only stations stay completely offline with zero network overhead, no extra DLLs, and the decoder thread sleeps when you aren't tuned to a custom station.

## Compatibility & Supported Runners

`local_radio.asi` locates the mapped **GTA VI Xbox Series v1.0.2.1** (`game_scarlett_master.exe`) image dynamically by code signature rather than by runner name, so it works across any runner that runs the `1.0.2.1` build and loads `.asi` plugins:

- **VODKA** (`mods/`)
- **Larp / Larp More Better (LMB)** (`mods/`)
- **LarpCity** (`mods/`)
- **VIctory / Vesper / YOTIKZ / Foxhound / Darner / OceanDrive** (`mods/`)
- **VISE** (`plugins/`)

`Install-Local-Radio.cmd` automatically detects all of these runner folders and picks `mods/` or `plugins/` accordingly.

## Install

### Installer
1. Close the game.
2. Run `Install-Local-Radio.cmd`, pick `[1] Install / Update`, and choose your runner folder (where `vodka.exe`, `larp.exe`, `larp-launcher.exe`, `lmb.toml`, etc. is).
3. Put your music into subfolders inside the `stations/` folder it opens:

```text
stations/
  Synthwave FM/
    icon.png        (optional)
    station.ini     (optional: name=, shuffle=, volume=, radio_clock=, pause_with_radio=)
    links.txt       (optional: Spotify / Apple Music / YouTube / YouTube Music / Deezer / Tidal URLs)
    track1.mp3
    track2.flac
  Hip-Hop/
    song.m4a
```

4. Launch the game and open the radio wheel.

If your music is already somewhere else on disk, run the game once so `local_radio.ini` gets created next to `local_radio.asi`, then change `stations_dir` to that folder path.

### Manual
Grab `local_radio.asi` from Releases and drop it into your runner's `mods/` folder (or `plugins/` if you use VISE). Create a `stations/` folder next to it and add your station subfolders.

## Streaming Links (Spotify, Apple Music, YouTube / YouTube Music, Deezer & Tidal)

You can populate any station from streaming track, album, or playlist links by dropping a `links.txt` file inside `stations/<StationName>/` (one URL per line; blank lines and `#` comments are ignored):

```text
# stations/Vice Vibes/links.txt
https://open.spotify.com/playlist/37i9dQZF1DXdLEN7aqioXM
https://music.apple.com/us/album/example/123456789
https://music.youtube.com/playlist?list=RDCLAK5uy_example
https://www.deezer.com/us/playlist/example-id
https://tidal.com/browse/playlist/example-id
```

- **Backend:** Powered by [Sabrina Listens](https://github.com/hech765/sabrina-listens) (run locally at `http://127.0.0.1:8000` or point `backend_url` at your hosted HTTPS instance).
- **Stream-first playback:** Stations with `links.txt` appear on the radio wheel immediately (displaying `Syncing stream...` until the first track arrives). Tracks download in small batches into `stations/<StationName>/stream_cache/` so playback starts as soon as the first song lands, and `.sabrina_synced.tsv` caches synced tracks so they play offline on future launches without re-downloading.
- **Pause through the in-game radio:** Because tracks stream straight into GTA VI's native radio engine with zero external Spotify/music app needed, turning the car radio **OFF** in the wheel pauses streaming playlist stations (`links.txt`) at the exact second, and turning it back **ON** resumes cleanly from that exact second. Opening the **Map / Pause Menu** automatically freezes playback clocks and hides the HUD so glancing at the map never desyncs or skips tracks.
  - Local-only folders still behave like live broadcast radio (`radio_clock = true`) by default, while `links.txt` stations default to pause-on-radio-off (`radio_clock = false`).
  - Override globally in `local_radio.ini` (`[general]`) or per station in `station.ini` with `radio_clock = true/false` — or its inverse alias `pause_with_radio = true/false` (setting `pause_with_radio = true` is equivalent to `radio_clock = false`).
- **Zero overhead when unused:** If no station has a `links.txt` (or `enabled = false`), no background sync thread is started and `winhttp.dll` is never loaded.
- **Configuration (`local_radio.ini`):**

```ini
[streaming]
enabled = true
backend_url = http://127.0.0.1:8000
format = mp3          # mp3, flac, m4a, aac, original
quality = 320         # 320, 256, or 192 (for mp3)
max_tracks_per_link = 50
session_id =          # optional X-Chords-Session (auto-generated if empty)
```

Press `F9` in-game after editing `links.txt` to trigger a live resync without restarting.

## Controls

All bindings can be changed in `local_radio.ini`. When you open the radio wheel on a custom station, a frameless native-style **song progress bar** (`M:SS` elapsed / total) and **volume bar** appear directly underneath the radio wheel (`show_hud = true`, adjustable with `hud_x` / `hud_y`). Adjusting volume while driving displays only the minimal single-row volume bar, and opening the Map / Pause Menu hides the overlay automatically.

- Next / previous song: `End` / `Home` (controller: hold D-pad Left + `B` / `X`)
- Play / pause: `Pause` (controller: hold D-pad Left + `RS`)
- Volume up / down: `=` / `-` — hold to slide smoothly (controller: hold D-pad Left + `Y` / `LS`)
- Rescan folders without restarting: `F9`

## Performance & Footprint

Designed to have effectively **zero FPS impact** compared to running the unmodded game:

- **GPU / Render:** No D3D12/Present hooks (does not touch the game's render pipeline, DLSS, or Frame Generation). The HUD layered window stays hidden (`SW_HIDE`, 0% GPU) during gameplay and only draws when the radio wheel is open or volume changes.
- **CPU:** ~0% when idle (the single decoder thread sleeps on a condition variable when you aren't listening to a custom station), and < 0.2% on modern CPUs while actively decoding at below-normal thread priority. The audio mixer hook is lock-free with zero allocations or syscalls.
- **Memory & VRAM:** ~4–10 MB RAM total (2.2 MB `.asi`, 256 KB lock-free ring buffer, 256 KB per station icon, and a lazily allocated, capped 8 MB 32-slot LRU album cover pool).

## Building

Written in C++20 (x86_64) using `miniaudio`, `stb_vorbis`, `stb_image`, and Windows Media Foundation. Statically linked into a single `.asi` so it only imports standard Windows DLLs.

Build with MSYS2 `mingw64` (`C:\msys64\mingw64\bin\g++.exe`):

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Package
```

## License

MIT. See [LICENSE](LICENSE). Not affiliated with Rockstar Games or Take-Two Interactive.
