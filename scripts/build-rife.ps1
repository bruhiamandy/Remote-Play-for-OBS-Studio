[CmdletBinding()]
param(
    [string]$MsysRoot,
    [string]$Generator = 'Visual Studio 18 2026'
)

$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true
$repo = Split-Path -Parent $PSScriptRoot
$deps = Join-Path $repo '.deps'
if (-not $MsysRoot) { $MsysRoot = Join-Path $deps 'msys64' }
$cmake = Join-Path $MsysRoot 'mingw64/bin/cmake.exe'

$commit = 'a7532fc3f9f8f008cd6eecd6f2ffe2a9698e0cf7'
$source = Join-Path $deps "rife-$commit"
$shaderNames = @(
    'rife_flow_tta_avg', 'rife_flow_tta_temporal_avg', 'rife_out_tta_temporal_avg',
    'rife_postproc', 'rife_postproc_tta', 'rife_preproc', 'rife_preproc_tta',
    'rife_v2_flow_tta_avg', 'rife_v2_flow_tta_temporal_avg', 'rife_v4_flow_tta_avg',
    'rife_v4_flow_tta_temporal_avg', 'rife_v4_timestep', 'rife_v4_timestep_tta',
    'warp', 'warp_pack4', 'warp_pack8'
)
$files = @('LICENSE', 'src/rife.cpp', 'src/rife.h', 'src/rife_ops.h', 'src/warp.cpp',
           'src/generate_shader_comp_header.cmake', 'models/rife-v4/flownet.bin', 'models/rife-v4/flownet.param')
$files += $shaderNames | ForEach-Object { "src/$_.comp" }
foreach ($file in $files) {
    $target = Join-Path $source $file
    if (Test-Path -LiteralPath $target) { continue }
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $target) | Out-Null
    curl.exe --fail --silent --show-error --location --retry 2 --output "$target.download" "https://raw.githubusercontent.com/nihui/rife-ncnn-vulkan/$commit/$file"
    Move-Item -LiteralPath "$target.download" -Destination $target -Force
}

$hashes = @{
    'models/rife-v4/flownet.bin' = 'F307230E32BFFEAEF5D27A1EA48EC4A67371F99E363FFDE1F0F62016A1F725B4'
    'models/rife-v4/flownet.param' = '1FEC6C821C62F9D9D81F529B6A44D678B2E3D354131251E7CA4DBD36FC2F0577'
}
foreach ($file in $hashes.Keys) {
    if ((Get-FileHash -LiteralPath (Join-Path $source $file)).Hash -ne $hashes[$file]) {
        throw "RIFE model checksum mismatch for $file."
    }
}

$name = 'ncnn-20250916-windows-vs2022'
$archive = Join-Path $deps "$name.zip"
if (-not (Test-Path -LiteralPath $archive)) {
    curl.exe --fail --silent --show-error --location --retry 2 --output "$archive.download" "https://github.com/Tencent/ncnn/releases/download/20250916/$name.zip"
    Move-Item -LiteralPath "$archive.download" -Destination $archive -Force
}
if ((Get-FileHash -LiteralPath $archive).Hash -ne '9F8820F72A3CDE2AA687FF9F445CCFC993DF63CF35EC5969C540CB38A33B611F') {
    throw 'ncnn archive checksum mismatch.'
}
$ncnnRoot = Join-Path $deps 'ncnn'
$ncnn = Join-Path $ncnnRoot "$name/x64/lib/cmake/ncnn"
if (-not (Test-Path -LiteralPath (Join-Path $ncnn 'ncnnConfig.cmake'))) {
    New-Item -ItemType Directory -Force -Path $ncnnRoot | Out-Null
    tar.exe -xf $archive -C $ncnnRoot
}

$build = Join-Path $repo 'build/rife'
$stage = Join-Path $repo 'dist/rife'
& $cmake -S (Join-Path $repo 'framegen/rife') -B $build -G $Generator -A x64 "-DRIFE_SOURCE=$source" "-Dncnn_DIR=$ncnn"
& $cmake --build $build --config Release
& $cmake --install $build --config Release --prefix $stage

$licenses = Join-Path $stage 'licenses'
$notices = @{
    'ncnn-LICENSE.txt' = 'https://raw.githubusercontent.com/Tencent/ncnn/20250916/LICENSE.txt'
    'glslang-LICENSE.txt' = 'https://raw.githubusercontent.com/nihui/glslang/8cd77a808d0bffa442ae9462d5e3a8141892ba5a/LICENSE.txt'
}
foreach ($file in $notices.Keys) {
    $target = Join-Path $licenses $file
    if (Test-Path -LiteralPath $target) { continue }
    curl.exe --fail --silent --show-error --location --retry 2 --output "$target.download" $notices[$file]
    Move-Item -LiteralPath "$target.download" -Destination $target -Force
}
