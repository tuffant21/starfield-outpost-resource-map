# Builds the plugin and creates the release zip: dist\OutpostResourceMap-<version>.zip
# Usage (from the repo folder):  powershell -ExecutionPolicy Bypass -File package.ps1 [-Version 0.1.0] [-Deps ..\deps]
param(
    [string]$Version = "0.1.0",
    [string]$Deps = "..\deps"
)
$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

# use cmake from PATH, or the copy that ships with Visual Studio
$cmake = (Get-Command cmake -ErrorAction SilentlyContinue).Source
if (-not $cmake) {
    $cmake = Get-ChildItem "${env:ProgramFiles(x86)}\Microsoft Visual Studio", "$env:ProgramFiles\Microsoft Visual Studio" -Recurse -Filter cmake.exe -ErrorAction SilentlyContinue |
        Where-Object FullName -like "*CMake\bin\cmake.exe" | Select-Object -First 1 -ExpandProperty FullName
}
if (-not $cmake) { throw "cmake not found: install CMake or the Visual Studio C++ workload" }

& $cmake -S . -B build -G "Visual Studio 17 2022" -A x64 "-DDEPS=$((Resolve-Path $Deps).Path -replace '\\','/')"
if ($LASTEXITCODE) { throw "cmake configure failed" }
& $cmake --build build --config Release
if ($LASTEXITCODE) { throw "build failed" }
if (-not (Test-Path build\Release\OutpostResourceMap.dll)) { throw "Build failed: OutpostResourceMap.dll not found" }

$stage = "dist\pkg"
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
New-Item -ItemType Directory "$stage\Data\SFSE\Plugins", "$stage\Licenses" | Out-Null
Copy-Item build\Release\OutpostResourceMap.dll "$stage\Data\SFSE\Plugins\"
Copy-Item "$Deps\imgui\LICENSE.txt"   "$stage\Licenses\ImGui-LICENSE.txt"
Copy-Item "$Deps\minhook\LICENSE.txt" "$stage\Licenses\MinHook-LICENSE.txt"
Copy-Item release\README.txt "$stage\README.txt"

$zip = "dist\OutpostResourceMap-$Version.zip"
if (Test-Path $zip) { Remove-Item $zip }
Compress-Archive -Path "$stage\Data", "$stage\Licenses", "$stage\README.txt" -DestinationPath $zip
Write-Host "Created $zip"
