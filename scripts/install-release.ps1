<#
.SYNOPSIS
  Builds the release plugin and installs it into the game: Data\SFSE\Plugins\OutpostResourceMap.dll.
.DESCRIPTION
  Replaces whatever is installed (a dev stub too). The game must be closed. Add -SkipBuild to install the last build as it is.
  Usage:  powershell -ExecutionPolicy Bypass -File scripts\install-release.ps1 [-SkipBuild] [-GameDir <folder>] [-Deps ..\deps] [-WhatIf]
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
if ((Test-GameRunning) -and -not $WhatIfPreference) { throw "Starfield is running. Close it first (the plugin cannot be replaced while it is loaded)." }

if (-not $SkipBuild) { Invoke-Build "build" $false $Deps }
if (-not (Test-Path $script:ReleaseDll)) { throw "Nothing to install: $script:ReleaseDll does not exist (run without -SkipBuild)." }

$before = Get-InstalledKind $plugins
if ($PSCmdlet.ShouldProcess($plugins, "install the release build (replaces: $before)")) {
    New-Item -ItemType Directory -Force $plugins | Out-Null
    Copy-Item $script:ReleaseDll (Join-Path $plugins $script:DllName) -Force
    $target = Join-Path $plugins $script:DllName
    if ((Get-FileHashShort $target) -ne (Get-FileHashShort $script:ReleaseDll)) { throw "The installed file does not match the build." }
    Write-Host "Installed the release build ($(Get-FileHashShort $target)) in $plugins" -ForegroundColor Green
}
