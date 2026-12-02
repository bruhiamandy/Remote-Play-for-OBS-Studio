[CmdletBinding()]
param(
    [string]$MsysRoot,
    [string]$ObsRoot = 'C:/Program Files/obs-studio',
    [string]$RtxSdkRoot,
    [string]$RtxGenerator = 'Visual Studio 18 2026',
    [string]$VfxSdkRoot
)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true

$repo = Split-Path -Parent $PSScriptRoot
$deps = Join-Path $repo '.deps'
if (-not $MsysRoot) { $MsysRoot = Join-Path $deps 'msys64' }
$bin = Join-Path $MsysRoot 'mingw64/bin'
$cmake = Join-Path $bin 'cmake.exe'
$ctest = Join-Path $bin 'ctest.exe'
$env:PATH = "$bin;$env:PATH"
if (-not (Test-Path -LiteralPath $cmake)) {
    throw 'Install the MINGW64 CMake and Chiaki build tools or pass -MsysRoot.'
}

function Get-PinnedRepository([string]$Uri, [string]$Tag, [string]$Commit, [string]$Path) {
    if (-not (Test-Path -LiteralPath (Join-Path $Path '.git'))) {
        git clone --depth 1 --branch $Tag -- $Uri $Path
    }
    if ((git -C $Path rev-parse HEAD).Trim() -ne $Commit) {
        throw "$Path does not point to the pinned $Tag commit."
    }
}

New-Item -ItemType Directory -Force -Path $deps | Out-Null
$obs = Join-Path $deps 'obs'
$chiaki = Join-Path $deps 'chiaki'
$sdk = Join-Path $deps 'obs-sdk'
Get-PinnedRepository 'https://github.com/obsproject/obs-studio.git' '33.0.3' 'f2aa9ce69caa7239ef26660b5889de4f53d9880e' $obs
Get-PinnedRepository 'https://github.com/chiaki-ng/chiaki-ng.git' 'v1.10.1' 'f30da0aaeb96fc0026cc03683153f682352e7d7c' $chiaki
git -C $chiaki submodule update --init --depth 1 -- third-party/curl third-party/gf-complete third-party/jerasure third-party/nanopb

$patch = Join-Path $PSScriptRoot 'chiaki-win32-thread-handles.patch'
$PSNativeCommandUseErrorActionPreference = $false
git -C $chiaki apply --ignore-space-change --reverse --check -- $patch 2>$null
$patched = $LASTEXITCODE -eq 0
$PSNativeCommandUseErrorActionPreference = $true
if (-not $patched) { git -C $chiaki apply --ignore-space-change -- $patch }

if (-not (Test-Path -LiteralPath (Join-Path $sdk 'include/libavcodec/avcodec.h'))) {
    $archive = Join-Path $deps 'obs-deps.zip'
    if (-not (Test-Path -LiteralPath $archive)) {
        curl.exe --fail --location --retry 2 -o $archive 'https://github.com/obsproject/obs-deps/releases/download/2026-10-23/windows-deps-2026-10-23-x64.zip'
    }
    if ((Get-FileHash -LiteralPath $archive).Hash -ne '7508972a867a0ef68c26cd8bdba61fd999edd0a92fa9eb9585774de9bf51bfbe') {
        throw 'OBS dependency archive SHA-256 mismatch.'
    }
    New-Item -ItemType Directory -Force -Path $sdk | Out-Null
    tar.exe -xf $archive -C $sdk
}

$build = Join-Path $repo 'build'
& $cmake -S $repo -B $build -G Ninja '-DCMAKE_BUILD_TYPE=Release' "-DOBS_ROOT=$ObsRoot"
& $cmake --build $build --parallel
& $ctest --test-dir $build --output-on-failure

if ($RtxSdkRoot) {
    $adapter = Join-Path $build 'rtx'
    & $cmake -S (Join-Path $repo 'rtx') -B $adapter -G $RtxGenerator -A x64 "-DRTX_VIDEO_SDK=$RtxSdkRoot"
    & $cmake --build $adapter --config Release
}
if ($VfxSdkRoot) {
    $adapter = Join-Path $build 'framegen'
    & $cmake -S (Join-Path $repo 'framegen') -B $adapter -G $RtxGenerator -A x64 "-DVFX_SDK_ROOT=$VfxSdkRoot"
    & $cmake --build $adapter --config Release
}
