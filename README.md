# GTA VI Local Multi-Station Radio (`local_radio.asi`)

A lightweight, offline, **local-files-only** custom radio mod for **GTA VI (Xbox build `1.0.2.1` on Windows via VODKA / Larp / VISE)**.

## Features
- **Multi-Station Radio Wheel:** Every subfolder inside `stations\` becomes its own station on the in-game radio wheel (up to 32 stations).
- **Native In-Game Audio:** Streams 48 kHz stereo PCM directly into GTA VI's WavePlayer audio mixer (car stereo spatialization, muffled doors, distance fade, radio volume slider, carrier headroom matching).
- **Minimal Resource Footprint:**
  - Single statically linked `.asi` DLL (no external runtime DLLs, no `ffmpeg`/`yt-dlp`, no background helper processes).
  - **0% CPU** when tuned to vanilla stations or on foot (single decoder thread sleeps until a custom station plays).
  - ~256 KB lock-free audio ring buffer; zero heap allocations or locks on the game's audio mixer thread.
- **Format Support:** `.mp3`, `.flac`, `.wav`, `.ogg` (native `miniaudio` + `stb_vorbis`), plus `.m4a`, `.aac`, `.wma`, `.opus` (via built-in Windows Media Foundation fallback).
- **Loudness Normalization:** Automatically matches built-in GTA VI stations (`-14 LUFS`) using ReplayGain tags or fast cached K-weighted measurements + soft peak limiter.
- **Now Playing & Custom Icons:** Reads ID3v2/v1, FLAC/OGG Vorbis comments, and MP4 tags (with `"Artist - Title"` filename fallback). Loads per-station `icon.png` / `logo.png` (256×256) or generates a distinct neon vinyl badge automatically.
- **Radio Clock & Resume:** Stations advance virtually while you listen to other stations, and remember your track/timestamp across game restarts.

## Installation (VODKA)
1. Copy `build\local_radio.asi` into your **VODKA** mods/plugins folder (e.g., `<VODKA>\mods\` or `<VODKA>\plugins\` if using VISE).
2. Create a `stations\` folder right next to `local_radio.asi` (or launch once to auto-generate `local_radio.ini` and `stations\`), then add one subfolder per station:
   ```text
   <VODKA>\mods\
   ├── local_radio.asi
   ├── local_radio.ini
   └── stations\
       ├── Vice Synthwave\
       │   ├── icon.png          (optional 256x256 wheel icon)
       │   ├── station.ini       (optional: name=, shuffle=, volume=)
       │   ├── Track 1.mp3
       │   └── Track 2.flac
       └── Chill Lo-Fi\
           ├── beat1.ogg
           └── beat2.m4a
   ```
   *Tip:* You can point `stations_dir = D:\Music\MyStations` in `local_radio.ini` to keep your music anywhere on disk without copying files.

## Default Controls (configurable in `local_radio.ini`)
| Action | Keyboard | Controller |
| :--- | :--- | :--- |
| Next track | `End` | Hold **D-pad Left** + **B** |
| Previous track (or restart if >3s in) | `Home` | Hold **D-pad Left** + **X** |
| Play / Pause | `Pause` | — |
| Station volume up / down | `=` / `-` | — |
| Live rescan music folders | `F9` | — |

## Building from Source
Requires MSYS2 `mingw64` (`C:\msys64\mingw64\bin\g++.exe`):
```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1
```
Output: `build\local_radio.asi` (and runs `build\test_core.exe`).
