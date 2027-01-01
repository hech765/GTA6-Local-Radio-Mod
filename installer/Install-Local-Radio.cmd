@echo off
setlocal
title GTA VI Local Multi-Station Radio - Installer
set "LR_SCRIPT=%~f0"
set "LR_DIR=%~dp0"
set "LR_ARG=%~1"
powershell -NoProfile -ExecutionPolicy Bypass -STA -Command "$c = Get-Content -LiteralPath $env:LR_SCRIPT -Raw; $m = '#__PS_' + 'START__'; $i = $c.IndexOf($m); if ($i -lt 0) { Write-Host 'Installer payload missing.' -ForegroundColor Red; Read-Host 'Press Enter to exit'; exit 1 }; & ([scriptblock]::Create($c.Substring($i + $m.Length))) $env:LR_DIR $env:LR_ARG"
if errorlevel 1 (
    echo.
    pause
)
exit /b %errorlevel%

#__PS_START__
param(
    [string]$ScriptDir,
    [string]$DragTarget
)

$ErrorActionPreference = 'Stop'
$script:DragTarget = $DragTarget
$Repo = 'hech765/GTA6-Local-Radio-Mod'
$AsiName = 'local_radio.asi'
$RunnerMarkers = @(
    'tequila.exe', 'tequila-launcher.exe', 'Play-Tequila.cmd',
    'darner.exe', 'darner-launcher.exe',
    'suspect.exe', 'suspect-launcher.exe',
    'vodka.exe', 'vodka-launcher.exe', 'vodka-continued.exe',
    'larp.exe', 'larp-launcher.exe', 'larpslop.exe', 'larpcity.exe', 'larpcity-launcher.exe',
    'lmb.toml', 'lmb.exe', 'lmb-launcher.exe',
    'anachronic.exe', 'anachronic-launcher.exe',
    'victory.exe', 'victory-nvidia.exe', 'foxhound.exe', 'vesper.exe', 'yotikz.exe',
    'oceandrive.exe', 'scarlettport.exe', 'cnf.exe', 'cnf-launcher.exe', 'pengvin.exe',
    'RecompLauncher.exe', 'AmericasLauncher.exe', 'VILauncher.exe',
    'vise.exe', 'vise-core.dll', 'vicehook.dll'
)
$GenericAsiLoaders = @('dinput8.dll', 'winmm.dll', 'version.dll', 'xinput1_3.dll', 'dsound.dll')

function Show-Header {
    try { Clear-Host } catch {}
    Write-Host '============================================================' -ForegroundColor Cyan
    Write-Host '  GTA VI Local Multi-Station Radio - Easy Installer' -ForegroundColor White
    Write-Host "  https://github.com/$Repo" -ForegroundColor DarkGray
    Write-Host '============================================================' -ForegroundColor Cyan
    Write-Host ''
}

function Test-HasRunnerExe([string]$Dir) {
    if (-not (Test-Path -LiteralPath $Dir -PathType Container)) { return $false }
    foreach ($marker in $RunnerMarkers) {
        if (Test-Path -LiteralPath (Join-Path $Dir $marker) -PathType Leaf) { return $true }
    }
    return $false
}

function Test-IsGenericModFolder([string]$Dir) {
    if (-not (Test-Path -LiteralPath $Dir -PathType Container)) { return $false }
    $hasMods = (Test-Path -LiteralPath (Join-Path $Dir 'mods') -PathType Container) -or
               (Test-Path -LiteralPath (Join-Path $Dir 'plugins') -PathType Container)
    if (-not $hasMods) { return $false }
    foreach ($dll in $GenericAsiLoaders) {
        if (Test-Path -LiteralPath (Join-Path $Dir $dll) -PathType Leaf) { return $true }
    }
    return $false
}

function Find-RunnerFolders {
    $direct = New-Object System.Collections.Generic.List[object]
    $generic = New-Object System.Collections.Generic.List[object]
    $seen = New-Object 'System.Collections.Generic.HashSet[string]' ([System.StringComparer]::OrdinalIgnoreCase)

    $roots = @(
        $ScriptDir.TrimEnd('\'),
        (Split-Path -Parent $ScriptDir.TrimEnd('\')),
        'C:\Games', 'D:\Games', 'E:\Games',
        (Join-Path $env:USERPROFILE 'Games'),
        (Join-Path $env:USERPROFILE 'Desktop'),
        (Join-Path $env:USERPROFILE 'Downloads')
    ) | Where-Object { $_ -and (Test-Path -LiteralPath $_ -PathType Container) }

    $inspectDir = {
        param([string]$CandidateDir)
        $full = (Resolve-Path -LiteralPath $CandidateDir -ErrorAction SilentlyContinue).Path
        if (-not $full -or $seen.Contains($full)) { return }
        if (Test-HasRunnerExe $full) {
            $null = $seen.Add($full)
            $direct.Add([pscustomobject]@{ Path = $full; Generic = $false })
        } elseif (Test-IsGenericModFolder $full) {
            $null = $seen.Add($full)
            $generic.Add([pscustomobject]@{ Path = $full; Generic = $true })
        }
    }

    foreach ($r in $roots) {
        & $inspectDir $r
        try {
            Get-ChildItem -LiteralPath $r -Directory -ErrorAction SilentlyContinue | ForEach-Object {
                & $inspectDir $_.FullName
            }
        } catch {}
    }

    $combined = New-Object System.Collections.Generic.List[object]
    foreach ($d in $direct) { $combined.Add($d) }
    foreach ($g in $generic) { $combined.Add($g) }
    return ,$combined
}

function Select-FolderGui {
    Add-Type -AssemblyName System.Windows.Forms
    $owner = New-Object System.Windows.Forms.Form
    $owner.TopMost = $true
    $dlg = New-Object System.Windows.Forms.FolderBrowserDialog
    $dlg.Description = 'Select your GTA VI runner folder (Tequila, Darner, Suspect, VODKA, LMB, Anachronic, LarpCity, VIctory, VISE, etc.)'
    $dlg.ShowNewFolderButton = $false
    $res = $dlg.ShowDialog($owner)
    $owner.Dispose()
    if ($res -eq [System.Windows.Forms.DialogResult]::OK) { return $dlg.SelectedPath }
    return $null
}

function Pick-RunnerFolder {
    $runnerDir = $null

    if ($script:DragTarget) {
        if (Test-Path -LiteralPath $script:DragTarget -PathType Container) {
            $runnerDir = $script:DragTarget
        } elseif (Test-Path -LiteralPath $script:DragTarget -PathType Leaf) {
            $runnerDir = Split-Path -Parent $script:DragTarget
        }
        $script:DragTarget = $null
    }

    if (-not $runnerDir) {
        Write-Host 'Looking for your GTA VI runner folder (Tequila, Darner, Suspect, VODKA, LMB, Anachronic, VISE, etc.)...' -ForegroundColor DarkGray
        $candidates = Find-RunnerFolders

        if ($candidates.Count -gt 0) {
            Write-Host ''
            Write-Host 'Found runner folder(s):' -ForegroundColor Yellow
            for ($i = 0; $i -lt $candidates.Count; $i++) {
                $item = $candidates[$i]
                $tag = if ($item.Generic) { ' (generic mods folder)' } else { '' }
                Write-Host ("  [{0}] {1}{2}" -f ($i + 1), $item.Path, $tag)
            }
            Write-Host '  [B] Browse for another folder...'
            Write-Host ''
            $pick = Read-Host 'Select folder [1]'
            if ([string]::IsNullOrWhiteSpace($pick)) { $pick = '1' }
            if ($pick -match '^[0-9]+$') {
                $idx = [int]$pick - 1
                if ($idx -ge 0 -and $idx -lt $candidates.Count) {
                    $runnerDir = $candidates[$idx].Path
                }
            } elseif ($pick -ieq 'B') {
                $runnerDir = Select-FolderGui
            }
        } else {
            Write-Host 'No runner folder auto-detected. Opening folder picker...' -ForegroundColor Yellow
            $runnerDir = Select-FolderGui
        }
    }

    if (-not $runnerDir) {
        Write-Host 'Cancelled.' -ForegroundColor Yellow
        return $null
    }

    $runnerDir = $runnerDir.Trim().Trim('"').TrimEnd('\')
    if (-not (Test-Path -LiteralPath $runnerDir -PathType Container)) {
        Write-Host "ERROR: Folder does not exist: $runnerDir" -ForegroundColor Red
        return $null
    }

    # Warn if user picked the game data folder instead of the runner folder
    if ((Test-Path -LiteralPath (Join-Path $runnerDir 'game_scarlett_master.exe')) -and -not (Test-HasRunnerExe $runnerDir)) {
        Write-Host ''
        Write-Host 'WARNING: That looks like the GTA VI game data folder (game_scarlett_master.exe).' -ForegroundColor Yellow
        Write-Host 'You should normally select the folder containing your runner (tequila.exe, darner.exe, suspect.exe, vodka.exe, larp.exe, anachronic.exe, etc.) instead.' -ForegroundColor Yellow
        $cont = Read-Host 'Install here anyway? (y/N)'
        if ($cont -ine 'y') { return $null }
    }

    return $runnerDir
}

function Resolve-TargetDir([string]$RunnerDir) {
    if (Test-Path -LiteralPath (Join-Path $RunnerDir 'plugins') -PathType Container) {
        return (Join-Path $RunnerDir 'plugins')
    }
    if (Test-Path -LiteralPath (Join-Path $RunnerDir 'mods') -PathType Container) {
        return (Join-Path $RunnerDir 'mods')
    }
    if (Test-Path -LiteralPath (Join-Path $RunnerDir 'vise-core.dll') -PathType Leaf) {
        return (Join-Path $RunnerDir 'plugins')
    }
    return (Join-Path $RunnerDir 'mods')
}

function Ensure-LinksFile([string]$StationsDir, [string]$StationName = 'Streaming Radio') {
    if (-not (Test-Path -LiteralPath $StationsDir -PathType Container)) {
        New-Item -ItemType Directory -Force -Path $StationsDir | Out-Null
    }
    $cleanName = ($StationName -replace '[<>:"/\\|?*]', '').Trim().Trim('.')
    if ([string]::IsNullOrWhiteSpace($cleanName)) { $cleanName = 'Streaming Radio' }
    $stationDir = Join-Path $StationsDir $cleanName
    if (-not (Test-Path -LiteralPath $stationDir -PathType Container)) {
        New-Item -ItemType Directory -Force -Path $stationDir | Out-Null
    }
    $linksPath = Join-Path $stationDir 'links.txt'
    if (-not (Test-Path -LiteralPath $linksPath -PathType Leaf)) {
        $template = @(
            '# GTA VI Local Radio - Streaming Links',
            '# Paste Spotify, Apple Music, YouTube / YouTube Music, Deezer, Tidal, Qobuz, or Plex links below (one URL per line).',
            '# Works out of the box with zero server, zero API keys, and zero cookies!',
            '# For Plex: set plex_url and plex_token under [streaming] in local_radio.ini (no yt-dlp needed!).',
            '# Lines starting with # are ignored. Save this file and launch GTA VI (or press F9 in-game to rescan).',
            '#',
            '# Examples (remove the leading # to enable):',
            '# https://open.spotify.com/playlist/37i9dQZF1DXdLEN7aqioXM',
            '# https://music.apple.com/us/album/example/123456789',
            '# https://music.youtube.com/watch?v=dQw4w9WgXcQ',
            '# https://www.deezer.com/us/playlist/example-id',
            '# https://tidal.com/browse/track/example-id',
            '# https://open.qobuz.com/track/12345678',
            '# plex://playlist/42',
            ''
        ) -join "`r`n"
        $utf8NoBom = New-Object System.Text.UTF8Encoding($false)
        [System.IO.File]::WriteAllText($linksPath, $template, $utf8NoBom)
    }
    return $linksPath
}

function Find-LinksFiles([string]$StationsDir) {
    $found = New-Object System.Collections.Generic.List[string]
    if (-not (Test-Path -LiteralPath $StationsDir -PathType Container)) { return ,$found }
    $rootLinks = Join-Path $StationsDir 'links.txt'
    if (Test-Path -LiteralPath $rootLinks -PathType Leaf) {
        $found.Add($rootLinks)
    }
    try {
        Get-ChildItem -LiteralPath $StationsDir -Directory -ErrorAction SilentlyContinue | Sort-Object Name | ForEach-Object {
            $p = Join-Path $_.FullName 'links.txt'
            if (Test-Path -LiteralPath $p -PathType Leaf) {
                $found.Add($p)
            }
        }
    } catch {}
    return ,$found
}

function Get-InstalledYtDlpPath([string]$TargetDir) {
    $onedir = Join-Path $TargetDir 'tools\yt-dlp\yt-dlp.exe'
    if (Test-Path -LiteralPath $onedir -PathType Leaf) { return $onedir }
    $legacy = Join-Path $TargetDir 'tools\yt-dlp.exe'
    if (Test-Path -LiteralPath $legacy -PathType Leaf) { return $legacy }
    return $null
}

function Install-YtDlp([string]$TargetDir) {
    # Use official one-folder yt-dlp_win.zip (extracted once to tools\yt-dlp\) instead of the
    # single-file PyInstaller .exe so there is ZERO %TEMP%\_MEI unpacking and ZERO Windows Defender
    # re-scan lag during playlist sync!
    $ytdlpZipUrl = 'https://github.com/yt-dlp/yt-dlp/releases/latest/download/yt-dlp_win.zip'
    $toolsDir = Join-Path $TargetDir 'tools'
    $destDir = Join-Path $toolsDir 'yt-dlp'
    $destExe = Join-Path $destDir 'yt-dlp.exe'
    $legacyExe = Join-Path $toolsDir 'yt-dlp.exe'
    $tempZip = Join-Path $env:TEMP ('yt_dlp_win_' + [guid]::NewGuid().ToString('N') + '.zip')
    $tempExtract = Join-Path $env:TEMP ('yt_dlp_ext_' + [guid]::NewGuid().ToString('N'))
    $prevProgress = $ProgressPreference
    try {
        if (-not (Test-Path -LiteralPath $toolsDir -PathType Container)) {
            New-Item -ItemType Directory -Force -Path $toolsDir | Out-Null
        }
        Write-Host 'Downloading official yt-dlp_win.zip (one-folder build - zero temp unpacking lag)...' -ForegroundColor Cyan
        [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
        $ProgressPreference = 'SilentlyContinue'
        Invoke-WebRequest -Uri $ytdlpZipUrl -OutFile $tempZip -UseBasicParsing

        $zipInfo = Get-Item -LiteralPath $tempZip
        if ($zipInfo.Length -lt 1048576) {
            throw 'Downloaded yt-dlp_win.zip is unexpectedly small.'
        }

        Write-Host 'Extracting yt-dlp_win.zip...' -ForegroundColor DarkGray
        New-Item -ItemType Directory -Force -Path $tempExtract | Out-Null
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        [System.IO.Compression.ZipFile]::ExtractToDirectory($tempZip, $tempExtract)

        # Handle both flat zip (yt-dlp.exe at root) and single-subfolder zip (yt-dlp_win\yt-dlp.exe)
        $srcRoot = $tempExtract
        if (-not (Test-Path -LiteralPath (Join-Path $srcRoot 'yt-dlp.exe') -PathType Leaf)) {
            $subDirs = @(Get-ChildItem -LiteralPath $tempExtract -Directory -ErrorAction SilentlyContinue)
            if ($subDirs.Count -eq 1 -and (Test-Path -LiteralPath (Join-Path $subDirs[0].FullName 'yt-dlp.exe') -PathType Leaf)) {
                $srcRoot = $subDirs[0].FullName
            }
        }
        $candExe = Join-Path $srcRoot 'yt-dlp.exe'
        if (-not (Test-Path -LiteralPath $candExe -PathType Leaf)) {
            throw 'Extracted yt-dlp_win.zip did not contain yt-dlp.exe.'
        }
        $hdr = New-Object byte[] 2
        $fs = [System.IO.File]::OpenRead($candExe)
        try { $read = $fs.Read($hdr, 0, 2) } finally { $fs.Dispose() }
        if ($read -lt 2 -or $hdr[0] -ne 0x4D -or $hdr[1] -ne 0x5A) {
            throw 'Extracted yt-dlp.exe failed PE header validation.'
        }

        if (Test-Path -LiteralPath $destDir -PathType Container) {
            Remove-Item -LiteralPath $destDir -Recurse -Force
        }
        New-Item -ItemType Directory -Force -Path $destDir | Out-Null
        Copy-Item -Path (Join-Path $srcRoot '*') -Destination $destDir -Recurse -Force

        # Clean up legacy single-file tools\yt-dlp.exe now that one-folder build is installed
        if (Test-Path -LiteralPath $legacyExe -PathType Leaf) {
            Remove-Item -LiteralPath $legacyExe -Force -ErrorAction SilentlyContinue
        }

        $sizeMB = [math]::Round($zipInfo.Length / 1048576, 1)
        Write-Host "Installed yt-dlp one-folder build ($sizeMB MB) -> $destExe" -ForegroundColor Green
        return $true
    } catch {
        Write-Host ''
        Write-Host "WARNING: Could not install yt-dlp_win.zip: $($_.Exception.Message)" -ForegroundColor Yellow
        Write-Host 'The main Local Radio mod still works normally for local music files & Plex.' -ForegroundColor DarkGray
        Write-Host "You can retry anytime via option [6] or manually extract yt-dlp_win.zip into: $destDir" -ForegroundColor DarkGray
        return $false
    } finally {
        $ProgressPreference = $prevProgress
        if (Test-Path -LiteralPath $tempZip -PathType Leaf) {
            Remove-Item -LiteralPath $tempZip -Force -ErrorAction SilentlyContinue
        }
        if (Test-Path -LiteralPath $tempExtract -PathType Container) {
            Remove-Item -LiteralPath $tempExtract -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

function Install-Deno([string]$TargetDir) {
    $denoZipUrl = 'https://github.com/denoland/deno/releases/latest/download/deno-x86_64-pc-windows-msvc.zip'
    $toolsDir = Join-Path $TargetDir 'tools'
    $destExe = Join-Path $toolsDir 'deno.exe'
    $tempZip = Join-Path $env:TEMP ('deno_win_' + [guid]::NewGuid().ToString('N') + '.zip')
    $tempExtract = Join-Path $env:TEMP ('deno_ext_' + [guid]::NewGuid().ToString('N'))
    $prevProgress = $ProgressPreference
    try {
        if (-not (Test-Path -LiteralPath $toolsDir -PathType Container)) {
            New-Item -ItemType Directory -Force -Path $toolsDir | Out-Null
        }
        Write-Host 'Downloading official Deno JS runtime (helps yt-dlp solve YouTube challenges)...' -ForegroundColor Cyan
        [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
        $ProgressPreference = 'SilentlyContinue'
        Invoke-WebRequest -Uri $denoZipUrl -OutFile $tempZip -UseBasicParsing

        New-Item -ItemType Directory -Force -Path $tempExtract | Out-Null
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        [System.IO.Compression.ZipFile]::ExtractToDirectory($tempZip, $tempExtract)

        $candExe = Join-Path $tempExtract 'deno.exe'
        if (-not (Test-Path -LiteralPath $candExe -PathType Leaf)) {
            throw 'Extracted deno zip did not contain deno.exe.'
        }
        Copy-Item -LiteralPath $candExe -Destination $destExe -Force
        Write-Host "Installed Deno JS runtime -> $destExe" -ForegroundColor Green
        return $true
    } catch {
        Write-Host "WARNING: Could not install deno.exe: $($_.Exception.Message)" -ForegroundColor Yellow
        Write-Host 'yt-dlp will still run without Deno, or retry via option [6].' -ForegroundColor DarkGray
        return $false
    } finally {
        $ProgressPreference = $prevProgress
        if (Test-Path -LiteralPath $tempZip -PathType Leaf) { Remove-Item -LiteralPath $tempZip -Force -ErrorAction SilentlyContinue }
        if (Test-Path -LiteralPath $tempExtract -PathType Container) { Remove-Item -LiteralPath $tempExtract -Recurse -Force -ErrorAction SilentlyContinue }
    }
}

function Invoke-PreSync([string]$TargetDir) {
    $asiPath = Join-Path $TargetDir $AsiName
    if (-not (Test-Path -LiteralPath $asiPath -PathType Leaf)) {
        Write-Host "ERROR: $AsiName is not installed in $TargetDir. Run option [1] Install first." -ForegroundColor Red
        return
    }
    Write-Host ''
    Write-Host 'Pre-syncing links.txt before launching GTA VI (0% CPU lag in-game)...' -ForegroundColor Cyan
    Write-Host 'This uses the exact same matcher, cache, and cover art engine as the mod.' -ForegroundColor DarkGray
    Write-Host ''

    # Run inside a child PowerShell process so local_radio.asi is completely unloaded right after exit
    $childScript = @'
param([string]$AsiPath, [string]$ModDir)
$env:LOCAL_RADIO_PRESYNC = '1'
$escapedAsi = $AsiPath.Replace('\', '\\').Replace('"', '\"')
$code = @"
using System;
using System.Runtime.InteropServices;
public static class LocalRadioPreSyncHost {
    [DllImport("$escapedAsi", EntryPoint="local_radio_presync_w", CallingConvention=CallingConvention.Cdecl, CharSet=CharSet.Unicode)]
    public static extern int Run(string modDir);
}
"@
Add-Type -TypeDefinition $code
$rc = [LocalRadioPreSyncHost]::Run($ModDir)
if ($rc -lt 0) { exit 1 }
exit 0
'@
    $tempPs = Join-Path $env:TEMP ('lr_presync_' + [guid]::NewGuid().ToString('N') + '.ps1')
    try {
        Set-Content -LiteralPath $tempPs -Value $childScript -Encoding UTF8
        & powershell.exe -NoProfile -ExecutionPolicy Bypass -File $tempPs $asiPath $TargetDir
        if ($LASTEXITCODE -ne 0) {
            Write-Host ''
            Write-Host "Pre-sync exited with code $LASTEXITCODE. Check $(Join-Path $TargetDir 'local_radio_presync.log') for details." -ForegroundColor Yellow
        }
    } finally {
        if (Test-Path -LiteralPath $tempPs -PathType Leaf) {
            Remove-Item -LiteralPath $tempPs -Force -ErrorAction SilentlyContinue
        }
    }
}

function Do-Install {
    $runnerDir = Pick-RunnerFolder
    if (-not $runnerDir) { return }

    $targetDir = Resolve-TargetDir $runnerDir
    Write-Host ''
    Write-Host "Runner folder: $runnerDir" -ForegroundColor DarkGray
    Write-Host "Target folder: $targetDir" -ForegroundColor Cyan

    if (-not (Test-Path -LiteralPath $targetDir -PathType Container)) {
        New-Item -ItemType Directory -Force -Path $targetDir | Out-Null
    }

    # Check for local local_radio.asi beside installer first, otherwise download latest from GitHub
    $cleanScriptDir = $ScriptDir.TrimEnd('\')
    $parentScriptDir = Split-Path -Parent $cleanScriptDir
    $localCandidates = @(
        (Join-Path $cleanScriptDir $AsiName),
        (Join-Path $cleanScriptDir "build\$AsiName"),
        (Join-Path $parentScriptDir $AsiName),
        (Join-Path $parentScriptDir "build\$AsiName")
    )
    $srcAsi = $null
    foreach ($c in $localCandidates) {
        if ($c -and (Test-Path -LiteralPath $c -PathType Leaf)) {
            $srcAsi = $c
            break
        }
    }

    $tempFile = $null
    try {
        if (-not $srcAsi) {
            $url = "https://github.com/$Repo/releases/latest/download/$AsiName"
            $tempFile = Join-Path $env:TEMP ("local_radio_dl_" + [guid]::NewGuid().ToString('N') + '.asi')
            Write-Host "Downloading latest $AsiName from GitHub..." -ForegroundColor Cyan
            [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
            Invoke-WebRequest -Uri $url -OutFile $tempFile -UseBasicParsing
            $srcAsi = $tempFile
        } else {
            Write-Host "Using local plugin: $srcAsi" -ForegroundColor DarkGray
        }

        # Validate PE header (MZ)
        $bytes = [System.IO.File]::ReadAllBytes($srcAsi)
        if ($bytes.Length -lt 4096 -or $bytes[0] -ne 0x4D -or $bytes[1] -ne 0x5A) {
            throw "Invalid $AsiName binary (missing PE header or file too small)."
        }

        $destAsi = Join-Path $targetDir $AsiName
        Copy-Item -LiteralPath $srcAsi -Destination $destAsi -Force
    } catch {
        Write-Host ''
        Write-Host "ERROR: $($_.Exception.Message)" -ForegroundColor Red
        Write-Host 'Make sure GTA VI is completely closed and you have an internet connection.' -ForegroundColor Yellow
        return
    } finally {
        if ($tempFile -and (Test-Path -LiteralPath $tempFile)) {
            Remove-Item -LiteralPath $tempFile -Force -ErrorAction SilentlyContinue
        }
    }

    # Create default stations folder + starter station if none exist
    $stationsDir = Join-Path $targetDir 'stations'
    if (-not (Test-Path -LiteralPath $stationsDir -PathType Container)) {
        $starter = Join-Path $stationsDir 'My Radio'
        New-Item -ItemType Directory -Force -Path $starter | Out-Null
        $guide = @(
            'Drop your audio files (.mp3, .flac, .wav, .ogg, .m4a, .aac, .opus, .wma) into this folder!',
            '',
            'Want multiple custom stations on the radio wheel?',
            "Just create more folders inside 'stations\' (e.g. 'Synthwave FM', '90s Hip-Hop', 'Chill Lo-Fi').",
            'Each non-empty folder becomes its own station on the GTA VI radio wheel.',
            '',
            'Optional per-station files:',
            '  icon.png     - Any square image (auto-resized to 256x256) for the wheel icon.',
            '  station.ini  - Optional overrides: name=, shuffle=, volume=, radio_clock=, pause_with_radio=, order=',
            '  links.txt    - Spotify / Apple / YouTube / Deezer / Tidal / Qobuz / Plex URLs (one per line; zero-server!)'
        ) -join "`r`n"
        Set-Content -LiteralPath (Join-Path $starter 'PUT_MUSIC_HERE.txt') -Value $guide -Encoding UTF8
    }

    $onedirExe = Join-Path $targetDir 'tools\yt-dlp\yt-dlp.exe'
    $legacyExe = Join-Path $targetDir 'tools\yt-dlp.exe'
    $onedirInstalled = Test-Path -LiteralPath $onedirExe -PathType Leaf
    $legacyInstalled = Test-Path -LiteralPath $legacyExe -PathType Leaf
    Write-Host ''
    $enableStream = Read-Host 'Enable zero-server streaming links (Spotify/Apple/YT/Deezer/Tidal/Qobuz via yt-dlp)? (Y/n)'
    $primaryLinks = $null
    if ($enableStream -ine 'n') {
        if ($onedirInstalled) {
            Write-Host "Found existing one-folder yt-dlp at $onedirExe" -ForegroundColor DarkGray
            $updYt = Read-Host 'Update existing yt-dlp + Deno to latest? (y/N)'
            if ($updYt -ieq 'y') {
                $null = Install-YtDlp $targetDir
                $null = Install-Deno $targetDir
            } elseif (-not (Test-Path -LiteralPath (Join-Path $targetDir 'tools\deno.exe') -PathType Leaf)) {
                $null = Install-Deno $targetDir
            }
        } elseif ($legacyInstalled) {
            Write-Host 'Upgrading legacy single-file yt-dlp.exe to faster one-folder yt-dlp_win.zip + Deno...' -ForegroundColor Yellow
            $null = Install-YtDlp $targetDir
            $null = Install-Deno $targetDir
        } else {
            $null = Install-YtDlp $targetDir
            $null = Install-Deno $targetDir
        }
        $existingLinks = Find-LinksFiles $stationsDir
        if ($existingLinks.Count -gt 0) {
            $primaryLinks = $existingLinks[0]
        } else {
            $primaryLinks = Ensure-LinksFile $stationsDir 'Streaming Radio'
        }
    }

    $ytdlpActive = Get-InstalledYtDlpPath $targetDir
    Write-Host ''
    Write-Host '============================================================' -ForegroundColor Green
    Write-Host '  Installed successfully!' -ForegroundColor Green
    Write-Host '============================================================' -ForegroundColor Green
    Write-Host "  Plugin:   $(Join-Path $targetDir $AsiName)"
    Write-Host "  Stations: $stationsDir"
    if ($ytdlpActive) {
        Write-Host "  yt-dlp:   $ytdlpActive (zero-server streaming links ready)"
    } else {
        Write-Host '  yt-dlp:   Not installed (run option [6] anytime for zero-server streaming links)' -ForegroundColor DarkGray
    }
    if ($primaryLinks) {
        Write-Host "  Links:    $primaryLinks" -ForegroundColor Cyan
    }
    Write-Host ''
    Write-Host '  Next step: Paste music links into links.txt, or drop audio files into:' -ForegroundColor White
    Write-Host "    $stationsDir" -ForegroundColor Yellow
    Write-Host '  Each subfolder becomes its own radio station in GTA VI!' -ForegroundColor White
    Write-Host ''

    if ($primaryLinks) {
        $openLinks = Read-Host 'Open links.txt in Notepad now to paste your music links? (Y/n)'
        if ($openLinks -ine 'n') {
            Start-Process notepad.exe -ArgumentList "`"$primaryLinks`""
        }
        $openFolder = Read-Host 'Also open the stations folder? (y/N)'
        if ($openFolder -ieq 'y') {
            Start-Process explorer.exe -ArgumentList "`"$stationsDir`""
        }
    } else {
        $open = Read-Host 'Open the stations folder now? (Y/n)'
        if ($open -ine 'n') {
            Start-Process explorer.exe -ArgumentList "`"$stationsDir`""
        }
    }
}

function Do-OpenLinks {
    $runnerDir = Pick-RunnerFolder
    if (-not $runnerDir) { return }
    $targetDir = Resolve-TargetDir $runnerDir
    $stationsDir = Join-Path $targetDir 'stations'
    if (-not (Test-Path -LiteralPath $stationsDir -PathType Container)) {
        New-Item -ItemType Directory -Force -Path $stationsDir | Out-Null
    }

    $existing = Find-LinksFiles $stationsDir
    $chosen = $null

    if ($existing.Count -eq 0) {
        $chosen = Ensure-LinksFile $stationsDir 'Streaming Radio'
        Write-Host "Created $chosen" -ForegroundColor Green
    } else {
        Write-Host ''
        Write-Host 'Streaming station links.txt file(s):' -ForegroundColor Yellow
        for ($i = 0; $i -lt $existing.Count; $i++) {
            $rel = $existing[$i].Substring($stationsDir.Length).TrimStart('\')
            Write-Host ("  [{0}] {1}" -f ($i + 1), $rel)
        }
        Write-Host '  [N] Create a new streaming station...'
        Write-Host ''
        $pick = Read-Host 'Select links.txt to open [1]'
        if ([string]::IsNullOrWhiteSpace($pick)) { $pick = '1' }
        if ($pick -match '^[0-9]+$') {
            $idx = [int]$pick - 1
            if ($idx -ge 0 -and $idx -lt $existing.Count) {
                $chosen = $existing[$idx]
            }
        } elseif ($pick -ieq 'N') {
            $newName = Read-Host 'New station name (e.g. Vice Vibes)'
            if (-not [string]::IsNullOrWhiteSpace($newName)) {
                $chosen = Ensure-LinksFile $stationsDir $newName
                Write-Host "Created $chosen" -ForegroundColor Green
            }
        }
    }

    if ($chosen) {
        Write-Host "Opening $chosen in Notepad..." -ForegroundColor Cyan
        Start-Process notepad.exe -ArgumentList "`"$chosen`""
    }
}

function Do-InstallYtDlp {
    $runnerDir = Pick-RunnerFolder
    if (-not $runnerDir) { return }
    $targetDir = Resolve-TargetDir $runnerDir
    Write-Host ''
    Write-Host "Runner folder: $runnerDir" -ForegroundColor DarkGray
    Write-Host "Target folder: $targetDir" -ForegroundColor Cyan
    if (-not (Test-Path -LiteralPath $targetDir -PathType Container)) {
        New-Item -ItemType Directory -Force -Path $targetDir | Out-Null
    }
    $null = Install-YtDlp $targetDir
    $null = Install-Deno $targetDir
}

function Do-OpenStations {
    $runnerDir = Pick-RunnerFolder
    if (-not $runnerDir) { return }
    $targetDir = Resolve-TargetDir $runnerDir
    $stationsDir = Join-Path $targetDir 'stations'
    if (-not (Test-Path -LiteralPath $stationsDir -PathType Container)) {
        New-Item -ItemType Directory -Force -Path $stationsDir | Out-Null
    }
    Start-Process explorer.exe -ArgumentList "`"$stationsDir`""
}

function Do-AddStation {
    $runnerDir = Pick-RunnerFolder
    if (-not $runnerDir) { return }
    $targetDir = Resolve-TargetDir $runnerDir
    $stationsDir = Join-Path $targetDir 'stations'
    if (-not (Test-Path -LiteralPath $stationsDir -PathType Container)) {
        New-Item -ItemType Directory -Force -Path $stationsDir | Out-Null
    }

    Write-Host ''
    Write-Host 'Create a new custom radio station on the GTA VI radio wheel.' -ForegroundColor Cyan
    $rawName = Read-Host 'Station name (e.g. Vice Synthwave, 90s Hip-Hop)'
    if ([string]::IsNullOrWhiteSpace($rawName)) {
        Write-Host 'Cancelled.' -ForegroundColor Yellow
        return
    }
    $cleanName = ($rawName -replace '[<>:"/\\|?*]', '').Trim().Trim('.')
    if ([string]::IsNullOrWhiteSpace($cleanName)) {
        Write-Host 'ERROR: Station name contains only invalid folder characters.' -ForegroundColor Red
        return
    }

    $stationDir = Join-Path $stationsDir $cleanName
    $linksPath = Ensure-LinksFile $stationsDir $cleanName
    Write-Host ''
    Write-Host "Station ready: $stationDir" -ForegroundColor Green
    Write-Host "  - Drop local audio files (.mp3/.flac/.m4a/.wav/.ogg) into this folder, OR" -ForegroundColor DarkGray
    Write-Host "  - Paste streaming links (Spotify/Apple/YT/Tidal/Deezer/Qobuz/Plex) into links.txt" -ForegroundColor DarkGray
    Write-Host ''

    $openLinks = Read-Host 'Open links.txt in Notepad now? (Y/n)'
    if ($openLinks -ine 'n') {
        Start-Process notepad.exe -ArgumentList "`"$linksPath`""
    }
    $openDir = Read-Host 'Open the new station folder (for local files / icon.png)? (y/N)'
    if ($openDir -ieq 'y') {
        Start-Process explorer.exe -ArgumentList "`"$stationDir`""
    }
}

function Do-Diagnostics {
    $runnerDir = Pick-RunnerFolder
    if (-not $runnerDir) { return }
    $targetDir = Resolve-TargetDir $runnerDir
    $stationsDir = Join-Path $targetDir 'stations'
    $asiPath = Join-Path $targetDir $AsiName
    $iniPath = Join-Path $targetDir 'local_radio.ini'
    $logPath = Join-Path $targetDir 'local_radio.log'
    $presyncLog = Join-Path $targetDir 'local_radio_presync.log'

    Write-Host ''
    Write-Host '============================================================' -ForegroundColor Cyan
    Write-Host '  GTA VI Local Radio - Diagnostics / Health Check' -ForegroundColor White
    Write-Host '============================================================' -ForegroundColor Cyan
    Write-Host "  Runner folder:  $runnerDir"
    Write-Host "  Target folder:  $targetDir"

    if (Test-Path -LiteralPath $asiPath -PathType Leaf) {
        $fi = Get-Item -LiteralPath $asiPath
        $kb = [math]::Round($fi.Length / 1024, 1)
        Write-Host ("  Plugin (.asi):  OK ({0} KB, updated {1})" -f $kb, $fi.LastWriteTime.ToString('yyyy-MM-dd HH:mm')) -ForegroundColor Green
    } else {
        Write-Host "  Plugin (.asi):  MISSING -> Run option [1] Install / Update" -ForegroundColor Red
    }

    $onedirExe = Join-Path $targetDir 'tools\yt-dlp\yt-dlp.exe'
    $legacyExe = Join-Path $targetDir 'tools\yt-dlp.exe'
    if (Test-Path -LiteralPath $onedirExe -PathType Leaf) {
        Write-Host "  yt-dlp:         OK (fast one-folder build: $onedirExe)" -ForegroundColor Green
    } elseif (Test-Path -LiteralPath $legacyExe -PathType Leaf) {
        Write-Host "  yt-dlp:         LEGACY single-file build (run option [6] to upgrade for less lag)" -ForegroundColor Yellow
    } else {
        Write-Host "  yt-dlp:         NOT INSTALLED (streaming links except Plex require option [6])" -ForegroundColor Yellow
    }

    if (Test-Path -LiteralPath $iniPath -PathType Leaf) {
        $iniLines = Get-Content -LiteralPath $iniPath -ErrorAction SilentlyContinue
        $interesting = $iniLines | Where-Object { $_ -match '^\s*(wheel_order|show_hud|enabled|mode)\s*=' }
        Write-Host "  local_radio.ini: OK" -ForegroundColor Green
        foreach ($il in $interesting) {
            Write-Host ("    {0}" -f $il.Trim()) -ForegroundColor DarkGray
        }
    } else {
        Write-Host "  local_radio.ini: Will be auto-created on first game launch" -ForegroundColor DarkGray
    }

    Write-Host ''
    Write-Host '  Stations:' -ForegroundColor White
    $audioExts = @('.mp3', '.flac', '.wav', '.ogg', '.oga', '.m4a', '.aac', '.wma', '.opus')
    if (-not (Test-Path -LiteralPath $stationsDir -PathType Container)) {
        Write-Host "    MISSING: $stationsDir" -ForegroundColor Red
    } else {
        $stDirs = @(Get-ChildItem -LiteralPath $stationsDir -Directory -ErrorAction SilentlyContinue)
        if ($stDirs.Count -eq 0) {
            Write-Host '    No station folders found. Use option [2] Add New Radio Station.' -ForegroundColor Yellow
        }
        foreach ($sd in $stDirs) {
            $cacheDir = Join-Path $sd.FullName 'stream_cache'
            $allAudio = @(Get-ChildItem -LiteralPath $sd.FullName -Recurse -File -ErrorAction SilentlyContinue |
                Where-Object { $audioExts -contains $_.Extension.ToLowerInvariant() })
            $cachedAudio = @(if (Test-Path -LiteralPath $cacheDir -PathType Container) {
                Get-ChildItem -LiteralPath $cacheDir -File -ErrorAction SilentlyContinue |
                    Where-Object { $audioExts -contains $_.Extension.ToLowerInvariant() }
            })
            $localAudioCount = $allAudio.Count - $cachedAudio.Count

            $linksFile = Join-Path $sd.FullName 'links.txt'
            $activeLinks = 0
            $commentedLinks = 0
            $badSpaceLines = 0
            $likedMusicWarn = $false
            if (Test-Path -LiteralPath $linksFile -PathType Leaf) {
                foreach ($raw in (Get-Content -LiteralPath $linksFile -ErrorAction SilentlyContinue)) {
                    $t = $raw.Trim()
                    if ([string]::IsNullOrWhiteSpace($t)) { continue }
                    if ($t.StartsWith('#') -or $t.StartsWith(';')) {
                        if ($t -match 'https?://|spotify:|plex://') { $commentedLinks++ }
                        continue
                    }
                    if ($t -match '\s') { $badSpaceLines++ }
                    if ($t -match '[?&]list=LM(&|$)') { $likedMusicWarn = $true }
                    if ($t -match '^(https?://|spotify:|plex://)') { $activeLinks++ }
                }
            }

            Write-Host ("    - {0}: {1} local + {2} cached track(s), {3} active link(s)" -f $sd.Name, $localAudioCount, $cachedAudio.Count, $activeLinks) -ForegroundColor Cyan
            if ((Test-Path -LiteralPath $linksFile -PathType Leaf) -and $activeLinks -eq 0 -and $commentedLinks -gt 0) {
                Write-Host '      [WARN] links.txt has only commented (#) URLs - remove the leading # to enable!' -ForegroundColor Yellow
            }
            if ($badSpaceLines -gt 0) {
                Write-Host "      [WARN] links.txt has $badSpaceLines line(s) with spaces - put ONE URL per line!" -ForegroundColor Yellow
            }
            if ($likedMusicWarn) {
                Write-Host '      [WARN] YouTube Music Liked Music (list=LM) is private - copy songs into a Public/Unlisted playlist!' -ForegroundColor Yellow
            }
            if ($allAudio.Count -eq 0 -and $activeLinks -eq 0) {
                Write-Host '      [INFO] Empty station (skipped in-game until you add music files or links.txt URLs).' -ForegroundColor DarkGray
            }
        }
    }

    Write-Host ''
    $activeLog = if (Test-Path -LiteralPath $logPath -PathType Leaf) { $logPath }
                 elseif (Test-Path -LiteralPath $presyncLog -PathType Leaf) { $presyncLog }
                 else { $null }
    if ($activeLog) {
        Write-Host "  Recent log entries ($(Split-Path -Leaf $activeLog)):" -ForegroundColor White
        $logLines = @(Get-Content -LiteralPath $activeLog -ErrorAction SilentlyContinue)
        $warnLines = @($logLines | Where-Object { $_ -match 'fail|error|missing|skip|0 audio|abort|private|timeout|warn' })
        if ($warnLines.Count -gt 0) {
            Write-Host '    Warnings / Errors (last 8):' -ForegroundColor Yellow
            $warnLines | Select-Object -Last 8 | ForEach-Object { Write-Host ("      {0}" -f $_) -ForegroundColor Yellow }
        } else {
            Write-Host '    No errors or warnings found in log!' -ForegroundColor Green
        }
        Write-Host '    Last 5 log lines:' -ForegroundColor DarkGray
        $logLines | Select-Object -Last 5 | ForEach-Object { Write-Host ("      {0}" -f $_) -ForegroundColor DarkGray }
    } else {
        Write-Host '  Log file: Not created yet (launch GTA VI once or run Pre-Sync [5]).' -ForegroundColor DarkGray
    }
    Write-Host '============================================================' -ForegroundColor Cyan
}

function Do-PreSync {
    $runnerDir = Pick-RunnerFolder
    if (-not $runnerDir) { return }
    $targetDir = Resolve-TargetDir $runnerDir
    Invoke-PreSync $targetDir
}

function Do-Uninstall {
    $runnerDir = Pick-RunnerFolder
    if (-not $runnerDir) { return }
    $targetDir = Resolve-TargetDir $runnerDir
    $destAsi = Join-Path $targetDir $AsiName
    if (-not (Test-Path -LiteralPath $destAsi -PathType Leaf)) {
        Write-Host "$AsiName is not installed in $targetDir." -ForegroundColor Yellow
        return
    }
    try {
        Remove-Item -LiteralPath $destAsi -Force
        foreach ($extra in @('local_radio.log', 'local_radio_presync.log', 'loudness_cache.tsv', 'state.ini')) {
            $p = Join-Path $targetDir $extra
            if (Test-Path -LiteralPath $p -PathType Leaf) {
                Remove-Item -LiteralPath $p -Force -ErrorAction SilentlyContinue
            }
        }
        $ytdlpFile = Join-Path $targetDir 'tools\yt-dlp.exe'
        if (Test-Path -LiteralPath $ytdlpFile -PathType Leaf) {
            Remove-Item -LiteralPath $ytdlpFile -Force -ErrorAction SilentlyContinue
        }
        $ytdlpDir = Join-Path $targetDir 'tools\yt-dlp'
        if (Test-Path -LiteralPath $ytdlpDir -PathType Container) {
            Remove-Item -LiteralPath $ytdlpDir -Recurse -Force -ErrorAction SilentlyContinue
        }
        $toolsDir = Join-Path $targetDir 'tools'
        if ((Test-Path -LiteralPath $toolsDir -PathType Container) -and (@(Get-ChildItem -LiteralPath $toolsDir -Force -ErrorAction SilentlyContinue).Count -eq 0)) {
            Remove-Item -LiteralPath $toolsDir -Force -ErrorAction SilentlyContinue
        }
        Write-Host ''
        Write-Host "Uninstalled $AsiName from $targetDir." -ForegroundColor Green
        Write-Host "Your music files in 'stations\' and 'local_radio.ini' were kept safe." -ForegroundColor DarkGray
    } catch {
        Write-Host "ERROR: Could not remove $AsiName. Close GTA VI first. ($($_.Exception.Message))" -ForegroundColor Red
    }
}

try {
    Show-Header
    while ($true) {
        Write-Host '  [1] Install / Update Local Radio'
        Write-Host '  [2] Add New Radio Station (create folder + links.txt)'
        Write-Host '  [3] Open / Edit links.txt (Spotify / Apple / YT / Deezer / Tidal / Qobuz / Plex)'
        Write-Host '  [4] Open Stations Folder (add local music files)'
        Write-Host '  [5] Pre-Sync links.txt now (download tracks before launching GTA VI)'
        Write-Host '  [6] Install / Update yt-dlp (fast one-folder build for streaming links)'
        Write-Host '  [7] Diagnostics / Health Check (check setup, links.txt & logs)'
        Write-Host '  [8] Uninstall Local Radio (keeps your music & links safe)'
        Write-Host '  [0] Exit'
        Write-Host ''
        $choice = Read-Host 'Choose an option [1]'
        if ([string]::IsNullOrWhiteSpace($choice)) { $choice = '1' }

        switch ($choice.Trim()) {
            '1' { Do-Install }
            '2' { Do-AddStation }
            '3' { Do-OpenLinks }
            '4' { Do-OpenStations }
            '5' { Do-PreSync }
            '6' { Do-InstallYtDlp }
            '7' { Do-Diagnostics }
            '8' { Do-Uninstall }
            '0' { exit 0 }
            default { Write-Host 'Invalid choice.' -ForegroundColor Red }
        }
        Write-Host ''
    }
} catch {
    Write-Host ''
    Write-Host "UNEXPECTED ERROR: $($_.Exception.Message)" -ForegroundColor Red
    Write-Host $_.ScriptStackTrace -ForegroundColor DarkGray
    Write-Host ''
    Read-Host 'Press Enter to exit'
    exit 1
}
