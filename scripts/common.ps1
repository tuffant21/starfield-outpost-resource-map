# Shared helpers for the scripts in this folder (dot-sourced: ". $PSScriptRoot\common.ps1"). Not meant to be run on its own.
Set-StrictMode -Version 2
$ErrorActionPreference = "Stop"

$script:RepoRoot = Split-Path -Parent $PSScriptRoot
$script:DllName = "OutpostResourceMap.dll"
$script:ReleaseDll = Join-Path $script:RepoRoot "build\Release\$($script:DllName)"
$script:DevStubDll = Join-Path $script:RepoRoot "build-dev\dev\$($script:DllName)"
$script:DevCoreDll = Join-Path $script:RepoRoot "build-dev\Release\OutpostResourceMapCore.dll"

# The game folder: -GameDir, else the STARFIELD_DIR environment variable, else the Starfield folder of any Steam library.
function Get-GameDir([string]$Override) {
    $candidates = @()
    if ($Override) { $candidates += $Override }
    if ($env:STARFIELD_DIR) { $candidates += $env:STARFIELD_DIR }
    $steam = Join-Path ${env:ProgramFiles(x86)} "Steam"
    $candidates += (Join-Path $steam "steamapps\common\Starfield")
    $vdf = Join-Path $steam "steamapps\libraryfolders.vdf"
    if (Test-Path $vdf) {
        foreach ($line in Get-Content $vdf) {
            if ($line -match '"path"\s+"([^"]+)"') { $candidates += (Join-Path ($Matches[1] -replace '\\\\', '\') "steamapps\common\Starfield") }
        }
    }
    foreach ($c in $candidates) {
        if (Test-Path (Join-Path $c "Starfield.exe")) { return (Resolve-Path $c).Path }
    }
    throw "Starfield was not found. Pass -GameDir <folder with Starfield.exe> or set the STARFIELD_DIR environment variable."
}

function Get-PluginDir([string]$GameDir) { Join-Path $GameDir "Data\SFSE\Plugins" }

function Test-GameRunning { [bool](Get-Process -Name "Starfield" -ErrorAction SilentlyContinue) }

# "release", "dev" (the hot reload stub) or "none": what is installed, told by the plugin name that is inside the stub.
function Get-InstalledKind([string]$PluginDir) {
    $dll = Join-Path $PluginDir $script:DllName
    if (-not (Test-Path $dll)) { return "none" }
    $text = [System.Text.Encoding]::GetEncoding(28591).GetString([System.IO.File]::ReadAllBytes($dll))
    if ($text.Contains("Outpost Resource Map (hot reload)")) { return "dev" }
    return "release"
}

# cmake from PATH, or the copy that ships with Visual Studio
function Find-CMake {
    $cmake = (Get-Command cmake -ErrorAction SilentlyContinue)
    if ($cmake) { return $cmake.Source }
    $found = Get-ChildItem "${env:ProgramFiles(x86)}\Microsoft Visual Studio", "$env:ProgramFiles\Microsoft Visual Studio" -Recurse -Filter cmake.exe -ErrorAction SilentlyContinue |
        Where-Object FullName -like "*CMake\bin\cmake.exe" | Select-Object -First 1 -ExpandProperty FullName
    if (-not $found) { throw "cmake not found: install CMake or the Visual Studio C++ workload" }
    return $found
}

# Configures (when needed) and builds one folder. -HotReload builds the developer build (stub + core).
function Invoke-Build([string]$Folder, [bool]$HotReload, [string]$Deps) {
    $cmake = Find-CMake
    $build = Join-Path $script:RepoRoot $Folder
    $flag = if ($HotReload) { "ON" } else { "OFF" }
    $depsPath = (Resolve-Path (Join-Path $script:RepoRoot $Deps)).Path -replace '\\', '/'
    & $cmake -S $script:RepoRoot -B $build -A x64 "-DHOT_RELOAD=$flag" "-DDEPS=$depsPath"
    if ($LASTEXITCODE) { throw "cmake configure failed" }
    & $cmake --build $build --config Release
    if ($LASTEXITCODE) { throw "build failed" }
}

function Get-FileHashShort([string]$Path) { (Get-FileHash $Path -Algorithm SHA256).Hash.Substring(0, 12).ToLower() }
