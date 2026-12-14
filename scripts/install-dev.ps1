<#
.SYNOPSIS
  Builds the developer (hot reload) plugin and installs its stub into the game.
.DESCRIPTION
  The stub stays in Data\SFSE\Plugins and loads the core DLL straight from build-dev\Release, so after the first install a change only needs a rebuild of the
  core and F11 in the game (no restart). When the stub is already installed this script rebuilds just that: it works while the game runs.
  Installing the stub itself needs the game closed.
  Usage:  powershell -ExecutionPolicy Bypass -File scripts\install-dev.ps1 [-SkipBuild] [-GameDir <folder>] [-Deps ..\deps] [-WhatIf]
#>
[CmdletBinding(SupportsShouldProcess)]
param(
    [switch]$SkipBuild,
    [string]$GameDir,
    [string]$Deps = "..\deps"
)
. "$PSScriptRoot\common.ps1"

$game = Get-GameDir $GameDir
$plugins = Get-PluginDir $game
$kind = Get-InstalledKind $plugins

if (-not $SkipBuild) { Invoke-Build "build-dev" $true $Deps }
if (-not (Test-Path $script:DevStubDll) -or -not (Test-Path $script:DevCoreDll)) { throw "The developer build is missing (run without -SkipBuild)." }

if ($kind -eq "dev") {
    Write-Host "The dev stub is already installed: the core was rebuilt ($(Get-FileHashShort $script:DevCoreDll))." -ForegroundColor Green
    if (Test-GameRunning) { Write-Host "Press F11 in the game to load it." }
    return
}

if ((Test-GameRunning) -and -not $WhatIfPreference) { throw "Starfield is running. Close it first (installing the stub needs the game closed; after that, rebuilds only need F11)." }
if ($PSCmdlet.ShouldProcess($plugins, "install the dev stub (replaces: $kind)")) {
    New-Item -ItemType Directory -Force $plugins | Out-Null
    Copy-Item $script:DevStubDll (Join-Path $plugins $script:DllName) -Force
    if ((Get-InstalledKind $plugins) -ne "dev") { throw "The installed file is not the dev stub." }
    Write-Host "Installed the dev stub in $plugins" -ForegroundColor Green
    Write-Host "It loads $script:DevCoreDll. After a change: scripts\install-dev.ps1, then F11 in the game."
}
