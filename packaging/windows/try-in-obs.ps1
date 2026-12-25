# Starts the real OBS for Windows with the plugin from the built zip in dist/, for a plugin without a side panel (one with a panel
# has src/dock/try/try-in-obs.ps1). OBS is a portable one of the pinned version in a new temporary folder; what is checked is in
# packaging/try_in_obs.py, the same as on Linux and macOS. OBS's log: dist/obs-proof.
# The same file is in all NTJ plugins.
param([string]$Dist = 'dist')
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$root = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
$dist = (Resolve-Path (Join-Path $root $Dist)).Path
$name = (Select-String -Path (Join-Path $root 'CMakeLists.txt') -Pattern '^project\(([A-Za-z0-9_-]+) VERSION').Matches[0].Groups[1].Value
$pins = Join-Path $root 'docker/build-windows.sh'
$version = (Select-String -Path $pins -Pattern '^OBS_VERSION=([0-9.]+)').Matches[0].Groups[1].Value
$sha256 = (Select-String -Path $pins -Pattern '^WIN_SHA256=([0-9a-f]{64})').Matches[0].Groups[1].Value
$base = if ($env:RUNNER_TEMP) { $env:RUNNER_TEMP } else { [System.IO.Path]::GetTempPath() }
$work = Join-Path $base ("ntj-obs-" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $work | Out-Null

Write-Host "== OBS $version, portable"
Write-Host ([System.Environment]::OSVersion.VersionString)
$zip = Join-Path $work 'obs.zip'
curl.exe --fail --location --silent --show-error --retry 3 --retry-all-errors --max-time 900 -o $zip "https://github.com/obsproject/obs-studio/releases/download/$version/OBS-Studio-$version-Windows-x64.zip"
if ($LASTEXITCODE -ne 0) { throw "the download of OBS ended with exit code $LASTEXITCODE" }
if ((Get-FileHash -Algorithm SHA256 $zip).Hash -ne $sha256) { throw 'the OBS zip does not have the pinned SHA-256' }
Add-Type -AssemblyName System.IO.Compression.FileSystem
$obs = Join-Path $work 'obs'
[System.IO.Compression.ZipFile]::ExtractToDirectory($zip, $obs)
New-Item -ItemType File -Path (Join-Path $obs 'portable_mode.txt') | Out-Null

$built = @(Get-ChildItem -Path $dist -Filter "$name-*windows-x64.zip")
if ($built.Count -ne 1) { throw "expected one built zip of $name in $dist, found $($built.Count)" }
$plugins = Join-Path $obs 'plugins'
New-Item -ItemType Directory -Force -Path $plugins | Out-Null
[System.IO.Compression.ZipFile]::ExtractToDirectory($built[0].FullName, $plugins)

python (Join-Path $root 'packaging/try_in_obs.py') --obs (Join-Path $obs 'bin/64bit/obs64.exe') --config (Join-Path $obs 'config/obs-studio') `
    --out (Join-Path $dist 'obs-proof') --no-driver
exit $LASTEXITCODE
