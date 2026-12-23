# GTA VI Local Multi-Station Radio (`local_radio.asi`)

Add **your own local music** as **multiple real radio stations** on GTA VI's in-game radio wheel—with zero streaming overhead, zero external tools, and native in-game car audio.

Built for **GTA VI (Xbox build `1.0.2.1` on Windows)** running via **VODKA**, **Larp**, **VISE**, or any compatible `.asi` runner.

**[⬇ Download 1-Click Installer (`Install-Local-Radio.cmd`)](https://github.com/hech765/GTA6-Local-Radio/releases/latest/download/Install-Local-Radio.cmd)** · **[Download Full ZIP](https://github.com/hech765/GTA6-Local-Radio/releases/latest/download/GTA6-Local-Radio.zip)** · **[All Releases](https://github.com/hech765/GTA6-Local-Radio/releases)**

---

## Quick Start (3 Steps)

1. **Close GTA VI**, then download and double-click **[`Install-Local-Radio.cmd`](https://github.com/hech765/GTA6-Local-Radio/releases/latest/download/Install-Local-Radio.cmd)** *(if Windows SmartScreen prompts, click **More info → Run anyway**)*.
2. Choose **[1] Install / Update** and select your **runner folder** (the folder with `vodka.exe`, `larp.exe`, etc.—it auto-detects common locations or opens a folder picker).
3. When it opens your **`stations\`** folder, drop your music into subfolders—**each subfolder becomes its own radio station on the wheel**:
   ```text
   stations\
   ├── Synthwave FM\
   │   ├── icon.png          (optional: custom wheel logo)
   │   ├── song1.mp3
   │   └── song2.flac
   └── 90s Hip-Hop\
       ├── track1.m4a
       └── Album Folder\     (nested subfolders work too)
           └── track2.ogg
   ```
4. **Launch GTA VI**, hop in a car, and open the radio wheel—your custom stations appear right on the dial!

> **Already have your music organized somewhere else?** Launch once so `local_radio.ini` is created next to `local_radio.asi`, open it in Notepad, and point `stations_dir = D:\Music\MyStations` to your existing folder—no need to copy files.

---

## Features
- **Multi-Station Radio Wheel:** Up to **32 custom stations** (one per folder under `stations\`), each with its own name, wheel icon, shuffle setting, volume, and virtual Radio Clock.
- **Native In-Game Audio:** Injects 48 kHz stereo audio directly into GTA VI's WavePlayer mixer—sounds come from your car stereo, muffle through closed doors, fade with distance, and follow the in-game radio volume slider.
- **Ultra-Lightweight & Offline:**
  - Single self-contained `.asi` DLL—**no external DLLs, no FFmpeg, no yt-dlp, no background processes, no network access**.
  - **0% CPU** when tuned to vanilla stations or on foot (single decoder thread sleeps until a custom station plays).
  - Lock-free 256 KB audio ring buffer—zero locks or allocations on the game's real-time audio mixer thread.
- **Wide Format Support:** `.mp3`, `.flac`, `.wav`, `.ogg` (native SIMD `miniaudio` + `stb_vorbis`), plus `.m4a`, `.aac`, `.wma`, `.opus` (built-in Windows Media Foundation fallback).
- **Volume Matched to In-Game Stations:** Reads ReplayGain tags or caches fast K-weighted loudness measurements (`-14 LUFS`) with a soft peak limiter so custom songs match built-in stations without clipping.
- **Now Playing & Custom Icons:** Reads ID3v2/v1, FLAC/OGG Vorbis comments, and MP4 tags (falls back to `"Artist - Title"` filenames). Drop any square `icon.png`/`logo.png` into a station folder, or let the mod auto-generate a distinct neon vinyl icon.

---

## Controls

All keyboard shortcuts can be customized in `local_radio.ini`.

| Action | Keyboard | Controller |
| :--- | :--- | :--- |
| Next track | `End` | Hold **D-pad Left** + **B** |
| Previous track *(restarts if >3s in)* | `Home` | Hold **D-pad Left** + **X** |
| Play / Pause | `Pause` | — |
| Station volume up / down | `=` / `-` | — |
| Rescan folders live (no restart) | `F9` | — |

---

## Optional Per-Station Overrides (`station.ini`)

Drop an optional `station.ini` inside any station subfolder to customize that station individually:

```ini
name = Vice Synthwave FM
shuffle = false
volume = 1.2
```

---

## Manual Install (No Installer)
1. Download `local_radio.asi` from the [latest release](https://github.com/hech765/GTA6-Local-Radio/releases/latest).
2. Drop `local_radio.asi` into your runner's **`mods\`** folder (standalone VODKA/Larp) or **`plugins\`** folder (VISE).
3. Create a **`stations\`** folder right next to `local_radio.asi` and add one subfolder per station with your music files inside.

---

## Troubleshooting
- **Stations don't appear?** Check `local_radio.log` next to `local_radio.asi`:
  - *No `local_radio.log` file:* Your runner didn't load the `.asi`. Make sure `local_radio.asi` is inside your runner's `mods\` or `plugins\` folder (next to `vodka.exe` / `larp.exe`), **not** inside the GTA VI game data folder.
  - *`local_radio.log` says no stations found:* Make sure each folder inside `stations\` contains at least one supported audio file.
  - *`WavePlayer vtable slot 0 mismatch`:* Another custom radio mod is already loaded—disable the other radio mod so only one hooks the WavePlayer.

---

## Building from Source
Requires MSYS2 `mingw64` (`C:\msys64\mingw64\bin\g++.exe`):
```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1
```
Builds `build\local_radio.asi`, runs `build\test_core.exe`, and packages `build\GTA6-Local-Radio.zip` + `build\SHA256SUMS.txt`.

## License
[MIT](LICENSE) — Not affiliated with Rockstar Games or Take-Two Interactive. Contains no game files or game code.
