param(
    [switch]$RebuildLibs,
    [switch]$SkipTests
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$mingw = "C:\msys64\mingw64\bin"
$gcc = Join-Path $mingw "gcc.exe"
$gpp = Join-Path $mingw "g++.exe"

if (-not (Test-Path $gpp)) {
    throw "MSYS2 mingw64 g++ not found at $gpp"
}

$env:PATH = "$mingw;$env:PATH"
$build = Join-Path $root "build"
New-Item -ItemType Directory -Force -Path $build | Out-Null

$libsObj = Join-Path $build "audio_libs.o"
$libsSrc = Join-Path $root "src\audio_libs.c"

if ($RebuildLibs -or -not (Test-Path $libsObj) -or ((Get-Item $libsSrc).LastWriteTime -gt (Get-Item $libsObj).LastWriteTime)) {
    Write-Host "[1/3] Compiling third-party single-header libraries (miniaudio, stb_vorbis, stb_image)..."
    & $gcc -O3 -ffunction-sections -fdata-sections -c $libsSrc -o $libsObj
    if ($LASTEXITCODE -ne 0) { throw "Failed to compile audio_libs.c" }
}

$cppSources = @(
    "src\hook.cpp",
    "src\engine_hooks.cpp",
    "src\tags.cpp",
    "src\icon_loader.cpp",
    "src\audio_decoder.cpp",
    "src\input.cpp",
    "src\station_manager.cpp"
) | ForEach-Object { Join-Path $root $_ }

$dllMain = Join-Path $root "src\dllmain.cpp"
$outAsi = Join-Path $build "local_radio.asi"

Write-Host "[2/3] Building local_radio.asi (x86_64, C++20, -O3, static runtime)..."
& $gpp -std=c++20 -O3 -Wall -Wextra -Wno-missing-field-initializers -Wno-cast-function-type `
    -ffunction-sections -fdata-sections -shared -s `
    -static -static-libgcc -static-libstdc++ "-Wl,--gc-sections" `
    $libsObj $cppSources $dllMain `
    -lpsapi -lole32 -luuid -lmfuuid `
    -o $outAsi
if ($LASTEXITCODE -ne 0) { throw "Failed to link local_radio.asi" }

$sizeKB = [math]::Round((Get-Item $outAsi).Length / 1024, 1)
Write-Host "Built: $outAsi ($sizeKB KB)"

if (-not $SkipTests) {
    $testExe = Join-Path $build "test_core.exe"
    $testSrc = Join-Path $root "tests\test_core.cpp"
    Write-Host "[3/3] Building & running unit tests..."
    & $gpp -std=c++20 -O2 -Wall -Wextra -Wno-missing-field-initializers -Wno-cast-function-type `
        -static -static-libgcc -static-libstdc++ `
        $libsObj $cppSources $testSrc `
        -lpsapi -lole32 -luuid -lmfuuid `
        -o $testExe
    if ($LASTEXITCODE -ne 0) { throw "Failed to build test_core.exe" }
    & $testExe
    if ($LASTEXITCODE -ne 0) { throw "Unit tests failed" }
}
