# Checks the installer's folder detection with empty stand-in runner folders.
$ErrorActionPreference = 'Stop'
$text = Get-Content -LiteralPath (Join-Path $PSScriptRoot '..\installer\Install-Local-Radio.cmd') -Raw
$mark = '#__PS_' + 'START__'
$errors = $null
$ast = [System.Management.Automation.Language.Parser]::ParseInput($text.Substring($text.IndexOf($mark) + $mark.Length), [ref]$null, [ref]$errors)
if ($errors) { $errors | Out-String | Write-Host; throw 'installer payload has syntax errors' }
$wanted = 'Test-HasRunnerExe', 'Resolve-RunnerDir', 'Resolve-TargetDir'
$ast.FindAll({ param($n) $n -is [System.Management.Automation.Language.FunctionDefinitionAst] -and $n.Name -in $wanted }, $false) |
    ForEach-Object { Invoke-Expression $_.Extent.Text }
$markers = $ast.Find({ param($n) $n -is [System.Management.Automation.Language.AssignmentStatementAst] -and $n.Left.Extent.Text -eq '$RunnerMarkers' }, $false)
Invoke-Expression $markers.Extent.Text

$root = Join-Path ([System.IO.Path]::GetTempPath()) ('lr_inst_' + [guid]::NewGuid().ToString('N'))
function New-Runner([string]$Name, [string[]]$Files) {
    foreach ($f in $Files) { New-Item -ItemType File -Force -Path (Join-Path (Join-Path $root $Name) $f) | Out-Null }
    return (Join-Path $root $Name)
}
function Check([string]$What, [string]$Got, [string]$Want) {
    if ($Got -ne $Want) { throw "FAIL ${What}: got '$Got', wanted '$Want'" }
    Write-Host "[PASS] $What"
}
try {
    $cnf = New-Runner 'cnf' @('launch.cmd', 'bin\cnf.exe', 'bin\vise_core.dll')
    Check 'CNF 2.0 main folder -> bin' (Resolve-RunnerDir $cnf) "$cnf\bin"
    Check 'CNF 2.0 bin folder stays' (Resolve-RunnerDir "$cnf\bin") "$cnf\bin"
    Check 'CNF 2.0 is detected' (Test-HasRunnerExe "$cnf\bin") 'True'
    Check 'CNF 2.0 uses plugins' (Resolve-TargetDir "$cnf\bin") "$cnf\bin\plugins"
    $vise = New-Runner 'vise' @('larp.exe', 'vise_core.dll')
    Check 'Current VISE uses plugins' (Resolve-TargetDir $vise) "$vise\plugins"
    $vodka = New-Runner 'vodka' @('vodka.exe')
    Check 'Other runners unchanged' (Resolve-RunnerDir $vodka) $vodka
    Check 'Other runners use mods' (Resolve-TargetDir $vodka) "$vodka\mods"
} finally {
    Remove-Item -LiteralPath $root -Recurse -Force -ErrorAction SilentlyContinue
}
