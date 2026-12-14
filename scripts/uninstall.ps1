<#
.SYNOPSIS
  Removes the plugin from the game folder.
.DESCRIPTION
  -Kind release  removes only the release build, -Kind dev only the dev stub, -Kind all (the default) removes whichever is installed.
  Your settings (controls.ini) and the log stay unless -RemoveSettings is given. The game should be closed; -Force tries anyway.
  Usage:  powershell -ExecutionPolicy Bypass -File scripts\uninstall.ps1 [-Kind release|dev|all] [-RemoveSettings] [-Force] [-GameDir <folder>] [-WhatIf]
#>
[CmdletBinding(SupportsShouldProcess)]
param(
    [ValidateSet("release", "dev", "all")][string]$Kind = "all",
    [switch]$RemoveSettings,
    [switch]$Force,
    [string]$GameDir
)
. "$PSScriptRoot\common.ps1"

$game = Get-GameDir $GameDir
$plugins = Get-PluginDir $game
$installed = Get-InstalledKind $plugins

if ($installed -eq "none") { Write-Host "Nothing to remove: $script:DllName is not in $plugins" }
elseif ($Kind -ne "all" -and $Kind -ne $installed) { Write-Host "Not removed: the installed plugin is the $installed build, not the $Kind build." }
else {
    if ((Test-GameRunning) -and -not $Force -and -not $WhatIfPreference) { throw "Starfield is running. Close it first, or add -Force to try anyway." }
    if ($PSCmdlet.ShouldProcess((Join-Path $plugins $script:DllName), "remove the $installed build")) {
        Remove-Item (Join-Path $plugins $script:DllName) -Force
        Write-Host "Removed the $installed build." -ForegroundColor Green
    }
}

if ($RemoveSettings) {
    $data = Join-Path ([Environment]::GetFolderPath("MyDocuments")) "My Games\Starfield\SFSE\OutpostResourceMap"
    if (Test-Path $data) {
        if ($PSCmdlet.ShouldProcess($data, "remove the settings folder")) { Remove-Item $data -Recurse -Force; Write-Host "Removed $data" -ForegroundColor Green }
    } else { Write-Host "No settings folder at $data" }
}
