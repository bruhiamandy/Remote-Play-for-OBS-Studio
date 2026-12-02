[CmdletBinding()]
param(
    [string]$ObsRoot = 'C:/Program Files/obs-studio',
    [string]$PluginsPath,
    [string]$RtxSdkRoot,
    [string]$RtxAdapter,
    [switch]$Portable
)
$ErrorActionPreference = 'Stop'

if ($PluginsPath) {
    $env:OBS_PLUGINS_PATH = (Resolve-Path -LiteralPath $PluginsPath).Path
}
if ($RtxSdkRoot) {
    if (-not $RtxAdapter) {
        $RtxAdapter = Join-Path (Split-Path -Parent $PSScriptRoot) 'build/rtx/Release/remoterec-vsr.dll'
    }
    $env:REMOTEREC_VSR_ADAPTER = (Resolve-Path -LiteralPath $RtxAdapter).Path
    $env:REMOTEREC_VSR_RUNTIME = (Resolve-Path -LiteralPath (Join-Path $RtxSdkRoot 'bin/Windows/x64/rel')).Path
}

$exe = Join-Path $ObsRoot 'bin/64bit/obs64.exe'
$launch = @{
    FilePath = $exe
    WorkingDirectory = Split-Path -Parent $exe
    WindowStyle = 'Normal'
}
if ($Portable) { $launch.ArgumentList = @('--portable', '--multi') }
Start-Process @launch
