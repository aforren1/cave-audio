# stage.ps1 - stage a built bw_audio engine into the Unreal plugin (bindings/unreal/BwAudio).
#
# The CMake build does this by itself after every build of the bw_audio target (root
# CMakeLists.txt, "stage the engine into the Unreal plugin"). This script is for the other case:
# you downloaded a release and want the plugin to use it without building anything.
#
#   powershell -ExecutionPolicy Bypass -File tools\unreal\stage.ps1 -From C:\path\to\release
#
# -From is a folder that holds bw_audio.dll and bw_audio.lib, directly or in a RelWithDebInfo
# subfolder, as a Windows release zip does. The header is taken from the same folder when it has
# one, else from this repo's include\. The three files must come from ONE build: the plugin
# refuses a DLL whose version is not the header's (BwAudioModule.cpp).
#
# ASCII only, like every .ps1 in this repo: Windows PowerShell 5.1 reads a script without a
# byte-order mark as the system codepage.
param(
    [Parameter(Mandatory = $true)][string]$From,
    [string]$Plugin = ''
)
$ErrorActionPreference = 'Stop'
# Not a parameter default: Windows PowerShell 5.1 has no $PSScriptRoot yet when it binds them.
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
if (-not $Plugin) { $Plugin = Join-Path $here '..\..\bindings\unreal\BwAudio' }

function Find-One([string]$name) {
    foreach ($dir in @($From, (Join-Path $From 'RelWithDebInfo'), (Join-Path $From 'Release'))) {
        $p = Join-Path $dir $name
        if (Test-Path $p) { return (Resolve-Path $p).Path }
    }
    return $null
}

$dll = Find-One 'bw_audio.dll'
$lib = Find-One 'bw_audio.lib'
if (-not $dll -or -not $lib) { throw "stage.ps1: no bw_audio.dll and bw_audio.lib under '$From'" }
$header = Join-Path $From 'bw_audio.h'
if (-not (Test-Path $header)) { $header = Join-Path $here '..\..\include\bw_audio.h' }
if (-not (Test-Path $header)) { throw "stage.ps1: no bw_audio.h beside the binaries or in the repo's include folder" }
$Plugin = (Resolve-Path $Plugin).Path

$binDir = Join-Path $Plugin 'Binaries\ThirdParty\BwAudioLibrary\Win64'
$libDir = Join-Path $Plugin 'Source\ThirdParty\BwAudioLibrary\Win64'
$incDir = Join-Path $Plugin 'Source\ThirdParty\BwAudioLibrary\include'
New-Item -ItemType Directory -Force $binDir, $libDir, $incDir | Out-Null
Copy-Item $dll $binDir -Force
Copy-Item $lib $libDir -Force
Copy-Item $header $incDir -Force
$pdb = [IO.Path]::ChangeExtension($dll, '.pdb')
if (Test-Path $pdb) { Copy-Item $pdb $binDir -Force }

Write-Host "staged into $Plugin"
Write-Host "  dll    $dll"
Write-Host "  lib    $lib"
Write-Host "  header $((Resolve-Path $header).Path)"