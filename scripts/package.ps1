[CmdletBinding()]
param(
    [string]$MsysRoot,
    [string]$Notes
)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true

$repo = Split-Path -Parent $PSScriptRoot
$deps = Join-Path $repo '.deps'
if (-not $MsysRoot) { $MsysRoot = Join-Path $deps 'msys64' }
$cmake = Join-Path $MsysRoot 'mingw64/bin/cmake.exe'
$build = Join-Path $repo 'build'
$version = (Get-Content -LiteralPath (Join-Path $build 'plugin-version.txt') -Raw).Trim()
$dist = Join-Path $repo 'dist'
$stage = Join-Path $dist 'release'
$licenseDir = Join-Path $stage 'licenses'
New-Item -ItemType Directory -Force -Path $licenseDir | Out-Null
& $cmake --install $build --prefix $stage

$upstream = @{
    'OBS-COPYING.txt' = 'obs/COPYING'
    'Chiaki-COPYING.txt' = 'chiaki/COPYING'
    'Chiaki-OpenSSL-exception.txt' = 'chiaki/LICENSES/AGPL-3.0-only-OpenSSL.txt'
    'curl-COPYING.txt' = 'chiaki/third-party/curl/COPYING'
    'gf-complete-LICENSE.txt' = 'chiaki/third-party/gf-complete/License.txt'
    'Jerasure-LICENSE.txt' = 'chiaki/third-party/jerasure/License.txt'
    'nanopb-LICENSE.txt' = 'chiaki/third-party/nanopb/LICENSE.txt'
    'FFmpeg-COPYING-GPLv2.txt' = 'obs-sdk/licenses/FFmpeg/COPYING.GPLv2'
}
foreach ($name in $upstream.Keys) {
    Copy-Item -LiteralPath (Join-Path $deps $upstream[$name]) -Destination (Join-Path $licenseDir $name)
}
foreach ($component in 'libgcc','libwinpthread','openssl','libevent','json-c','miniupnpc','opus') {
    $source = Join-Path $MsysRoot "mingw64/share/licenses/$component"
    Copy-Item -LiteralPath $source -Destination $licenseDir -Recurse -Force
}

if ($Notes) {
    Copy-Item -LiteralPath $Notes -Destination (Join-Path $stage 'INSTALL.txt') -Force
}
$archive = Join-Path $dist "obs-ps5-remoteplay-$version-win-x64.zip"
tar.exe -acf $archive -C $stage .
Get-FileHash -LiteralPath $archive
