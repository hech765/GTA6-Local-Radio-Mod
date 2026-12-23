@echo off
setlocal EnableExtensions EnableDelayedExpansion
title GTA VI Local Multi-Station Radio - Installer

set "REPO=hech765/GTA6-Local-Radio"
set "ASI_NAME=local_radio.asi"
set "SCRIPT_DIR=%~dp0"
set "DRAG_TARGET=%~1"

cls
echo ============================================================
echo   GTA VI Local Multi-Station Radio - Easy Installer
echo   https://github.com/%REPO%
echo ============================================================
echo.

:MAIN_MENU
echo   [1] Install / Update Local Radio
echo   [2] Open Stations Folder (add your music)
echo   [3] Uninstall Local Radio (keeps your music safe)
echo   [0] Exit
echo.
set "CHOICE="
set /p "CHOICE=Choose an option [1]: "
if "%CHOICE%"=="" set "CHOICE=1"
if "%CHOICE%"=="1" goto DO_INSTALL
if "%CHOICE%"=="2" goto DO_OPEN_STATIONS
if "%CHOICE%"=="3" goto DO_UNINSTALL
if "%CHOICE%"=="0" exit /b 0
echo Invalid choice.
echo.
goto MAIN_MENU

:: ------------------------------------------------------------
:: Locate or pick the runner folder (VODKA / Larp / VIctory / etc.)
:: ------------------------------------------------------------
:PICK_RUNNER
set "RUNNER_DIR="
if not "%DRAG_TARGET%"=="" (
    if exist "%DRAG_TARGET%\*" (
        set "RUNNER_DIR=%DRAG_TARGET%"
    ) else (
        for %%F in ("%DRAG_TARGET%") do set "RUNNER_DIR=%%~dpF"
    )
    set "DRAG_TARGET="
    goto VERIFY_RUNNER
)

echo Looking for your GTA VI runner folder (vodka.exe, larp.exe, etc.)...
set "FOUND_COUNT=0"
for %%D in (
    "%SCRIPT_DIR%."
    "%SCRIPT_DIR%.."
    "C:\Games"
    "D:\Games"
    "E:\Games"
    "%USERPROFILE%\Games"
    "%USERPROFILE%\Desktop"
    "%USERPROFILE%\Downloads"
) do (
    if exist "%%~fD" (
        call :CHECK_DIR "%%~fD"
        for /d %%S in ("%%~fD\*") do (
            call :CHECK_DIR "%%~fS"
        )
    )
)

if %FOUND_COUNT% GTR 0 (
    echo.
    echo Found runner folder^(s^):
    for /l %%I in (1,1,%FOUND_COUNT%) do (
        echo   [%%I] !FOUND_%%I!
    )
    echo   [B] Browse for another folder...
    echo.
    set "PICK="
    set /p "PICK=Select folder [1]: "
    if "!PICK!"=="" set "PICK=1"
    if /i "!PICK!"=="B" goto BROWSE_FOLDER
    for /l %%I in (1,1,%FOUND_COUNT%) do (
        if "!PICK!"=="%%I" (
            set "RUNNER_DIR=!FOUND_%%I!"
            goto VERIFY_RUNNER
        )
    )
)

:BROWSE_FOLDER
echo.
echo Please select your runner folder (the folder containing vodka.exe, larp.exe, etc.)...
for /f "usebackq delims=" %%P in (`powershell -NoProfile -STA -Command "Add-Type -AssemblyName System.Windows.Forms; $d = New-Object System.Windows.Forms.FolderBrowserDialog; $d.Description = 'Select your VODKA / Larp runner folder (contains vodka.exe or larp.exe)'; $d.ShowNewFolderButton = $false; if ($d.ShowDialog() -eq [System.Windows.Forms.DialogResult]::OK) { Write-Output $d.SelectedPath }"`) do (
    set "RUNNER_DIR=%%P"
)
if "%RUNNER_DIR%"=="" (
    echo Cancelled.
    goto :EOF
)

:VERIFY_RUNNER
if "%RUNNER_DIR:~-1%"=="\" set "RUNNER_DIR=%RUNNER_DIR:~0,-1%"
if not exist "%RUNNER_DIR%" (
    echo ERROR: Folder does not exist: %RUNNER_DIR%
    set "RUNNER_DIR="
    goto :EOF
)

:: Warn if the user accidentally picked the game data folder instead of the runner folder
if exist "%RUNNER_DIR%\game_scarlett_master.exe" (
    if not exist "%RUNNER_DIR%\vodka.exe" if not exist "%RUNNER_DIR%\larp.exe" if not exist "%RUNNER_DIR%\victory.exe" (
        echo.
        echo WARNING: That looks like the GTA VI game data folder (game_scarlett_master.exe).
        echo You should normally select the folder containing vodka.exe or larp.exe instead.
        set "CONT="
        set /p "CONT=Install here anyway? (y/N): "
        if /i not "!CONT!"=="y" (
            set "RUNNER_DIR="
            goto :EOF
        )
    )
)

:: Detect plugins folder (VISE uses plugins\, standalone VODKA/Larp uses mods\)
set "TARGET_DIR="
if exist "%RUNNER_DIR%\plugins" (
    set "TARGET_DIR=%RUNNER_DIR%\plugins"
) else if exist "%RUNNER_DIR%\mods" (
    set "TARGET_DIR=%RUNNER_DIR%\mods"
) else if exist "%RUNNER_DIR%\vise-core.dll" (
    set "TARGET_DIR=%RUNNER_DIR%\plugins"
) else (
    set "TARGET_DIR=%RUNNER_DIR%\mods"
)
goto :EOF

:CHECK_DIR
set "CAND=%~1"
for %%E in (vodka.exe vodka-launcher.exe larp.exe larpslop.exe victory.exe vesper.exe foxhound.exe darner.exe oceandrive.exe) do (
    if exist "%CAND%\%%E" (
        :: Deduplicate
        set "DUP=0"
        for /l %%K in (1,1,!FOUND_COUNT!) do (
            if /i "!FOUND_%%K!"=="%CAND%" set "DUP=1"
        )
        if "!DUP!"=="0" (
            set /a FOUND_COUNT+=1
            set "FOUND_!FOUND_COUNT!=%CAND%"
        )
        goto :EOF
    )
)
goto :EOF

:: ------------------------------------------------------------
:: [1] Install / Update
:: ------------------------------------------------------------
:DO_INSTALL
echo.
call :PICK_RUNNER
if "%RUNNER_DIR%"=="" (
    echo.
    pause
    goto MAIN_MENU
)

echo.
echo Target folder: %TARGET_DIR%
if not exist "%TARGET_DIR%" mkdir "%TARGET_DIR%"

:: Locate local_radio.asi next to installer, in build\, or download latest release from GitHub
set "SRC_ASI="
if exist "%SCRIPT_DIR%%ASI_NAME%" set "SRC_ASI=%SCRIPT_DIR%%ASI_NAME%"
if "%SRC_ASI%"=="" if exist "%SCRIPT_DIR%build\%ASI_NAME%" set "SRC_ASI=%SCRIPT_DIR%build\%ASI_NAME%"
if "%SRC_ASI%"=="" if exist "%SCRIPT_DIR%..\%ASI_NAME%" set "SRC_ASI=%SCRIPT_DIR%..\%ASI_NAME%"
if "%SRC_ASI%"=="" if exist "%SCRIPT_DIR%..\build\%ASI_NAME%" set "SRC_ASI=%SCRIPT_DIR%..\build\%ASI_NAME%"

set "TEMP_DL="
if "%SRC_ASI%"=="" (
    echo Downloading latest %ASI_NAME% from GitHub...
    set "TEMP_DL=%TEMP%\local_radio_download.asi"
    powershell -NoProfile -Command "[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12; Invoke-WebRequest -Uri 'https://github.com/%REPO%/releases/latest/download/%ASI_NAME%' -OutFile '%TEMP%\local_radio_download.asi' -UseBasicParsing"
    if errorlevel 1 (
        echo.
        echo ERROR: Download failed. Check your internet connection or download the ZIP from:
        echo   https://github.com/%REPO%/releases/latest
        echo.
        pause
        goto MAIN_MENU
    )
    set "SRC_ASI=%TEMP_DL%"
)

:: Verify valid PE binary (starts with MZ)
powershell -NoProfile -Command "$b = [System.IO.File]::ReadAllBytes('%SRC_ASI%'); if ($b.Length -lt 4096 -or $b[0] -ne 0x4D -or $b[1] -ne 0x5A) { exit 1 }"
if errorlevel 1 (
    echo ERROR: Downloaded/local %ASI_NAME% is not a valid Windows DLL.
    if not "%TEMP_DL%"=="" del /q "%TEMP_DL%" 2>nul
    pause
    goto MAIN_MENU
)

copy /y "%SRC_ASI%" "%TARGET_DIR%\%ASI_NAME%" >nul
if errorlevel 1 (
    echo.
    echo ERROR: Could not copy %ASI_NAME% to %TARGET_DIR%.
    echo Make sure GTA VI is completely closed and try again.
    if not "%TEMP_DL%"=="" del /q "%TEMP_DL%" 2>nul
    pause
    goto MAIN_MENU
)
if not "%TEMP_DL%"=="" del /q "%TEMP_DL%" 2>nul

:: Create default stations folder + starter station if none exist
set "STATIONS_DIR=%TARGET_DIR%\stations"
if not exist "%STATIONS_DIR%" (
    mkdir "%STATIONS_DIR%\My Radio" >nul 2>&1
    (
        echo Drop your audio files ^(.mp3, .flac, .wav, .ogg, .m4a, .aac, .opus, .wma^) into this folder!
        echo.
        echo Want multiple custom stations on the radio wheel?
        echo Just create more folders inside 'stations\' ^(e.g. 'Synthwave FM', '90s Hip-Hop', 'Chill Lo-Fi'^).
        echo Each non-empty folder becomes its own station on the GTA VI radio wheel.
        echo.
        echo Optional per-station files:
        echo   icon.png     - Any square image ^(auto-resized to 256x256^) for the wheel icon.
        echo   station.ini  - Optional overrides: name=, shuffle=, volume=
    ) > "%STATIONS_DIR%\My Radio\PUT_MUSIC_HERE.txt"
)

echo.
echo ============================================================
echo   Installed successfully!
echo ============================================================
echo   Plugin:   %TARGET_DIR%\%ASI_NAME%
echo   Stations: %STATIONS_DIR%
echo.
echo   Next step: Drop your music files into a folder inside:
echo     %STATIONS_DIR%
echo   Each subfolder becomes its own radio station in GTA VI!
echo.
set "OPEN_NOW="
set /p "OPEN_NOW=Open the stations folder now? (Y/n): "
if /i not "%OPEN_NOW%"=="n" start "" explorer "%STATIONS_DIR%"
echo.
pause
goto MAIN_MENU

:: ------------------------------------------------------------
:: [2] Open Stations Folder
:: ------------------------------------------------------------
:DO_OPEN_STATIONS
echo.
call :PICK_RUNNER
if "%RUNNER_DIR%"=="" (
    pause
    goto MAIN_MENU
)
if not exist "%TARGET_DIR%\stations" mkdir "%TARGET_DIR%\stations" >nul 2>&1
start "" explorer "%TARGET_DIR%\stations"
goto MAIN_MENU

:: ------------------------------------------------------------
:: [3] Uninstall (never deletes user music)
:: ------------------------------------------------------------
:DO_UNINSTALL
echo.
call :PICK_RUNNER
if "%RUNNER_DIR%"=="" (
    pause
    goto MAIN_MENU
)
if not exist "%TARGET_DIR%\%ASI_NAME%" (
    echo %ASI_NAME% is not installed in %TARGET_DIR%.
    pause
    goto MAIN_MENU
)
del /q "%TARGET_DIR%\%ASI_NAME%" 2>nul
if errorlevel 1 (
    echo ERROR: Could not remove %ASI_NAME%. Close GTA VI first.
    pause
    goto MAIN_MENU
)
del /q "%TARGET_DIR%\local_radio.log" 2>nul
del /q "%TARGET_DIR%\loudness_cache.tsv" 2>nul
del /q "%TARGET_DIR%\state.ini" 2>nul
echo.
echo Uninstalled %ASI_NAME% from %TARGET_DIR%.
echo Your music files in 'stations\' and 'local_radio.ini' were kept safe.
echo.
pause
goto MAIN_MENU
