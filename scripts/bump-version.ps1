<#
.SYNOPSIS
  Sets the plugin version everywhere it is written in the repository.
.DESCRIPTION
  The version of record is Pack(a, b, c, d) in src/main.cpp (a.b.c is what the release workflow publishes; d is not part of it). This script changes that and every
  other place that repeats it: the load log line, the dev stub, package.ps1, README.md, release/README.txt and release/nexus-page.md.
  Give the new version with -Version 1.2.0, or let -Bump major|minor|patch count up from the current one. A version that is not higher than the current one is
  refused (the pull request version check would fail on it) unless -Force is given. -Check only lists where the files disagree. Use -WhatIf to see what would change.
  The Nexus file description in release/nexus-page.md only gets the new number: its text is yours to edit.
  Usage:  powershell -ExecutionPolicy Bypass -File scripts\bump-version.ps1 -Version 1.2.0
          powershell -ExecutionPolicy Bypass -File scripts\bump-version.ps1 -Bump minor
          powershell -ExecutionPolicy Bypass -File scripts\bump-version.ps1 -Check
#>
[CmdletBinding(SupportsShouldProcess, DefaultParameterSetName = "Set")]
param(
    [Parameter(ParameterSetName = "Set", Position = 0)][string]$Version,
    [Parameter(ParameterSetName = "Bump")][ValidateSet("major", "minor", "patch")][string]$Bump,
    [Parameter(ParameterSetName = "Check")][switch]$Check,
    [switch]$Force
)
. "$PSScriptRoot\common.ps1"

# ---- files read and written as they are: the byte order mark and the line endings stay
function Read-Text([string]$Path) {
    $bytes = [System.IO.File]::ReadAllBytes($Path)
    $bom = $bytes.Length -ge 3 -and $bytes[0] -eq 0xEF -and $bytes[1] -eq 0xBB -and $bytes[2] -eq 0xBF
    $skip = if ($bom) { 3 } else { 0 }
    [pscustomobject]@{ Text = [System.Text.Encoding]::UTF8.GetString($bytes, $skip, $bytes.Length - $skip); Bom = $bom }
}
function Write-Text([string]$Path, [string]$Text, [bool]$Bom) {
    [System.IO.File]::WriteAllText($Path, $Text, (New-Object System.Text.UTF8Encoding($Bom)))
}

$packPattern = 'Pack\(\s*(\d+),\s*(\d+),\s*(\d+),\s*(\d+)\s*\)'
$mainPath = Join-Path $script:RepoRoot "src\main.cpp"
$main = Read-Text $mainPath
$m = [regex]::Match($main.Text, $packPattern)
if (-not $m.Success) { throw "Pack(a, b, c, d) was not found in src/main.cpp" }
$current = [version]("{0}.{1}.{2}" -f $m.Groups[1].Value, $m.Groups[2].Value, $m.Groups[3].Value)

# the places that repeat the version: file, what to look for (group 1 stays, group 2 is the number), and a name for the messages
$places = @(
    @{ File = "src\main.cpp"; Name = "the load log line"; Pattern = '(Outpost Resource Map )(\d+\.\d+\.\d+)( loading)' },
    @{ File = "src\dev\stub.cpp"; Name = "the dev stub"; Pattern = '(?m)^(\t\(\d+u << 24\)[^\r\n]*?,\s*// )(\d+\.\d+\.\d+)()' },
    @{ File = "package.ps1"; Name = "package.ps1 default"; Pattern = '(\[string\]\$Version = ")(\d+\.\d+\.\d+)(")' },
    @{ File = "README.md"; Name = "the README example"; Pattern = '(package\.ps1 -Version )(\d+\.\d+\.\d+)()' },
    @{ File = "release\README.txt"; Name = "the release README"; Pattern = '(?m)\A(Outpost Resource Map )(\d+\.\d+\.\d+)()' },
    @{ File = "release\nexus-page.md"; Name = "the Nexus page (version)"; Pattern = '(- Version: )(\d+\.\d+\.\d+)( \()' },
    @{ File = "release\nexus-page.md"; Name = "the Nexus page (zip name)"; Pattern = '(OutpostResourceMap-)(\d+\.\d+\.\d+)(\.zip)' },
    @{ File = "release\nexus-page.md"; Name = "the Nexus page (file description)"; Pattern = '(Description of the file: ")(\d+\.\d+\.\d+)(:)' }
)

if ($Check) {
    $bad = 0
    Write-Host "src\main.cpp Pack(): $current"
    foreach ($p in $places) {
        $t = (Read-Text (Join-Path $script:RepoRoot $p.File)).Text
        $found = [regex]::Match($t, $p.Pattern)
        if (-not $found.Success) { Write-Host ("  {0}: {1}: NOT FOUND" -f $p.File, $p.Name) -ForegroundColor Yellow; $bad++ }
        elseif ($found.Groups[2].Value -ne $current.ToString()) { Write-Host ("  {0}: {1}: {2}" -f $p.File, $p.Name, $found.Groups[2].Value) -ForegroundColor Red; $bad++ }
    }
    if ($bad) { Write-Host "$bad place(s) differ from the version in src\main.cpp." -ForegroundColor Red; exit 1 }
    Write-Host "Every place says $current." -ForegroundColor Green
    return
}

# ---- the new version
if ($Bump) {
    $new = switch ($Bump) {
        "major" { [version]("{0}.0.0" -f ($current.Major + 1)) }
        "minor" { [version]("{0}.{1}.0" -f $current.Major, ($current.Minor + 1)) }
        "patch" { [version]("{0}.{1}.{2}" -f $current.Major, $current.Minor, ($current.Build + 1)) }
    }
} elseif ($Version) {
    if ($Version -notmatch '^\d+\.\d+\.\d+$') { throw "A version is three numbers like 1.2.0 (got '$Version')." }
    $new = [version]$Version
} else {
    throw "Give the new version (-Version 1.2.0) or -Bump major|minor|patch. The current version is $current."
}
if ($new.Major -gt 255 -or $new.Minor -gt 255 -or $new.Build -gt 4095) { throw "Out of range: major and minor go up to 255, patch up to 4095." }
if ($new -le $current -and -not $Force) { throw "$new is not higher than the current $current (the pull request version check would fail). Add -Force to set it anyway." }
$newText = $new.ToString()

# ---- change the files
$changes = 0
function Update-File([string]$RelPath, [scriptblock]$Edit, [string]$What) {
    $path = Join-Path $script:RepoRoot $RelPath
    $file = Read-Text $path
    $text = & $Edit $file.Text
    if ($text -ceq $file.Text) { return }
    if ($PSCmdlet.ShouldProcess($RelPath, $What)) { Write-Text $path $text $file.Bom }
    $script:changes++
    Write-Host ("  {0,-24} {1}" -f $RelPath, $What)
}

Write-Host "Version $current -> $newText"
Update-File "src\main.cpp" {
    param($t)
    $t = [regex]::Replace($t, $packPattern, { param($x) "Pack($($new.Major), $($new.Minor), $($new.Build), $($x.Groups[4].Value))" }, 'None')
    foreach ($p in $places | Where-Object { $_.File -eq "src\main.cpp" }) { $t = [regex]::Replace($t, $p.Pattern, ('${1}' + $newText + '${3}')) }
    $t
} "Pack() and the load log line"

# stub: the packed number is written out as an expression, like Pack() does: (a << 24) | (b << 16) | (c << 4)
$expr = "(" + $new.Major + "u << 24)"
if ($new.Minor) { $expr += " | (" + $new.Minor + "u << 16)" }
if ($new.Build) { $expr += " | (" + $new.Build + "u << 4)" }
Update-File "src\dev\stub.cpp" {
    param($t)
    [regex]::Replace($t, '(?m)^(\t)\(\d+u << 24\)[^\r\n]*?,(\s*)// \d+\.\d+\.\d+', { param($x) "`t$expr,$($x.Groups[2].Value)// $newText" })
} "version data"

foreach ($p in $places | Where-Object { $_.File -ne "src\main.cpp" -and $_.File -ne "src\dev\stub.cpp" }) {
    $pattern = $p.Pattern
    Update-File $p.File {
        param($t)
        $r = New-Object System.Text.RegularExpressions.Regex($pattern)
        if (-not $r.IsMatch($t)) { Write-Warning "$($p.File): $($p.Name) was not found, left alone." }
        # the release README only has its title line; the other files have every occurrence replaced
        $count = if ($p.File -eq "release\README.txt") { 1 } else { -1 }
        $r.Replace($t, ('${1}' + $newText + '${3}'), $count)
    } $p.Name
}

if (-not $changes) { Write-Host "Nothing to change: everything already says $newText." }
else {
    Write-Host "Done. Edit the file description in release\nexus-page.md if the new version needs different words, then build and commit." -ForegroundColor Green
}
