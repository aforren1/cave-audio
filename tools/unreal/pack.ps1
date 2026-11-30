# pack.ps1 - build the installable Unreal plugin zip (bw_audio-unreal-<version>.zip).
#
# ASCII ONLY, deliberately: Windows PowerShell 5.1 reads a BOM-less .ps1 as ANSI, so a stray em-dash
# becomes mojibake and breaks the PARSER. CI runs pwsh, developers run 5.1. Keep it plain.
#
# This zip IS the distribution, the same way the Unity .tgz and the Godot zip are. A user unzips it
# into a project's Plugins folder and gets Plugins/BwAudio and Plugins/BwAudioNDisplay, with the
# native engine already inside the first. Both plugins ship as SOURCE: Unreal compiles a project
# plugin with the project, against that project's engine version, so there is no binary of ours to
# match to an Unreal release. The one prebuilt file is the engine DLL, and it does not link Unreal.
#
# Like the other two packs it stages into a CLEAN directory first, and for the SAME reason: the
# engine's three files (the DLL, the import library, the header) are gitignored build output, so
# anything that archives the working tree or the repository yields a plugin whose Build.cs refuses
# to build. The stage also keeps UnrealBuildTool's own output out, should a repo copy ever have
# been built in place.
#
#   powershell -File tools/unreal/pack.ps1 [-Version 0.24.0] [-OutDir dist/unreal] [-WindowsFrom <dir>]
#
# -WindowsFrom is a folder that holds bw_audio.dll and bw_audio.lib, directly or in a
# RelWithDebInfo or Release subfolder, with bw_audio.h beside them or at its top: a Windows release
# zip, CI's windows-pack-input/dist, or a build tree. Without it the three files the CMake build (or
# tools/unreal/stage.ps1) already staged into the plugin are packed. Pass it for anything you mean
# to hand out: a multi-config build stages on every configuration, so the copy in the plugin is
# whichever was built last, which can be Debug.
#
# The GIT TAG is the single source of truth for the version, as with the other two packs.
[CmdletBinding()]
param(
    [string] $Version,                 # optional: stamp this version (e.g. from a v0.24.0 tag)
    [string] $OutDir,                  # default: <repo>/dist/unreal
    [string] $WindowsFrom              # folder holding the PREBUILT engine; default: the plugin's own
)
$ErrorActionPreference = 'Stop'
$here = if ($PSScriptRoot) { $PSScriptRoot } else { Split-Path -Parent $MyInvocation.MyCommand.Path }
$repo = (Resolve-Path (Join-Path $here '../..')).Path
$src  = Join-Path $repo 'bindings/unreal'
if (-not $OutDir) { $OutDir = Join-Path $repo 'dist/unreal' }

# The engine's place inside BwAudio, relative to the plugin root. BwAudioLibrary.Build.cs names the
# same three paths and refuses to build without any one of them.
$relDll = 'Binaries/ThirdParty/BwAudioLibrary/Win64/bw_audio.dll'
$relLib = 'Source/ThirdParty/BwAudioLibrary/Win64/bw_audio.lib'
$relHdr = 'Source/ThirdParty/BwAudioLibrary/include/bw_audio.h'

if ($Version) {
    $Version = $Version -replace '^v', ''          # accept a raw git tag (v0.24.0) or a bare version
} else {
    # Same dev-version idea as the other packs: base tag + distance + hash, so a non-tag build is
    # honestly labeled rather than pretending to be a release.
    $Version = '0.0.0-dev'
    if (Get-Command git -ErrorAction SilentlyContinue) {
        try {
            $desc = & git -C $repo describe --tags --long --dirty --match 'v*' 2>$null
            if ($LASTEXITCODE -eq 0 -and $desc) {
                $desc = ($desc | Select-Object -First 1).Trim()
                if ($desc -match '^v?(.+?)-(\d+)-g([0-9a-fA-F]+)(-dirty)?$') {
                    $Version = if ([int]$Matches[2] -eq 0 -and -not $Matches[4]) { $Matches[1] }
                               else { "$($Matches[1])-dev.$($Matches[2]).g$($Matches[3])" }
                }
            }
        } catch { }
    }
}
Write-Host "packing the Unreal plugins $Version"

# ---- the engine's three files -----------------------------------------------------------------
if ($WindowsFrom) {
    $from = (Resolve-Path $WindowsFrom).Path
    Write-Host "==> taking the engine from $from"
    function Find-Engine([string] $name, [string[]] $subdirs) {
        foreach ($sub in $subdirs) {
            $p = Join-Path (Join-Path $from $sub) $name
            if (Test-Path $p) { return (Resolve-Path $p).Path }
        }
        return $null
    }
    $dll = Find-Engine 'bw_audio.dll' @('', 'RelWithDebInfo', 'Release', 'bin')
    $lib = Find-Engine 'bw_audio.lib' @('', 'RelWithDebInfo', 'Release', 'lib')
    $hdr = Find-Engine 'bw_audio.h'   @('', 'include')
    if (-not $dll -or -not $lib) { throw "-WindowsFrom '$from' has no bw_audio.dll and bw_audio.lib" }
    # The header falls back to this checkout's. The version comparison below is what makes that
    # safe: a header that is not the DLL's fails the pack.
    if (-not $hdr) { $hdr = Join-Path $repo 'include/bw_audio.h' }
} else {
    $dll = Join-Path $src "BwAudio/$relDll"
    $lib = Join-Path $src "BwAudio/$relLib"
    $hdr = Join-Path $src "BwAudio/$relHdr"
}
foreach ($f in $dll, $lib, $hdr) {
    if (-not (Test-Path $f) -or (Get-Item $f).Length -eq 0) {
        throw ("missing or empty: $f`nThe engine is build output. Build the bw_audio CMake target (it " +
               "stages the three files into the plugin), or pass -WindowsFrom <dir holding a built engine>. " +
               "A zip without them unpacks into a plugin that does not build.")
    }
}

# ---- the three must be ONE build --------------------------------------------------------------
# The plugin checks this at module load (BwAudioModule.cpp) and starts no engine on a mismatch, so a
# zip that pairs a header with another version's DLL builds, loads, and is then silent in somebody
# else's project. Ask the DLL here instead. The module accepts a patch difference, because one
# major.minor is one ABI; a pack does not, because all three are meant to come from one build.
$hText = [IO.File]::ReadAllText($hdr)
$hv = @()
foreach ($part in 'MAJOR', 'MINOR', 'PATCH') {
    if ($hText -notmatch "(?m)^\s*#define\s+BWA_VERSION_$part\s+(\d+)") { throw "no BWA_VERSION_$part in $hdr" }
    $hv += [int] $Matches[1]
}
$headerVersion = $hv -join '.'

if ([IntPtr]::Size -ne 8) { throw "this PowerShell is 32-bit and cannot load the x64 engine to read its version; run a 64-bit one" }
# Guarded, because a type cannot be added twice to one session (a dot-sourced or repeated run).
if (-not ('BwaPack.Win32' -as [type])) {
Add-Type -Namespace BwaPack -Name Win32 -MemberDefinition @'
[DllImport("kernel32", SetLastError = true, CharSet = CharSet.Unicode)]
public static extern IntPtr LoadLibraryW(string path);
[DllImport("kernel32", SetLastError = true, CharSet = CharSet.Ansi, BestFitMapping = false)]
public static extern IntPtr GetProcAddress(IntPtr module, string name);
[DllImport("kernel32")]
public static extern bool FreeLibrary(IntPtr module);
[UnmanagedFunctionPointer(CallingConvention.Cdecl)]
public delegate uint GetVersionFn();
'@
}
$module = [BwaPack.Win32]::LoadLibraryW($dll)
if ($module -eq [IntPtr]::Zero) {
    $code = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
    throw "could not load $dll to read its version (Win32 error $code). It needs the MSVC x64 runtime."
}
try {
    $proc = [BwaPack.Win32]::GetProcAddress($module, 'bwa_get_version')
    if ($proc -eq [IntPtr]::Zero) { throw "$dll exports no bwa_get_version: it is not a bw_audio engine" }
    $fn = [Runtime.InteropServices.Marshal]::GetDelegateForFunctionPointer($proc, [type] [BwaPack.Win32+GetVersionFn])
    $v = $fn.Invoke()
} finally {
    [void] [BwaPack.Win32]::FreeLibrary($module)
}
$dllVersion = "$(($v -shr 16) -band 0xFF).$(($v -shr 8) -band 0xFF).$($v -band 0xFF)"
if ($dllVersion -ne $headerVersion) {
    throw ("the engine is not one build: $dll says $dllVersion and $hdr says $headerVersion. " +
           "Take all three files from the same build.")
}
# A release version is the engine's own version, which the tag is pinned to. A dev version carries
# a suffix and is not compared: it names a commit after the tag, and the header changes only at one.
if ($Version -match '^\d+\.\d+\.\d+$' -and $Version -ne $headerVersion) {
    throw "packing version $Version, but the engine inside is $headerVersion (bw_audio.h and the DLL agree on that)"
}
Write-Host "engine ${dllVersion}: the DLL and the header agree"

# ---- stage ------------------------------------------------------------------------------------
# Kept after packing, not cleaned up: tools/dist/publish-branch.ps1 pushes this exact tree to the
# `unreal` branch, where its root holds the two plugin folders, so a project can take the branch as
# a git submodule under Plugins/. Mirrors the other two packs' stages.
$stage = Join-Path $repo 'build/unreal/plugins'
if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
New-Item -ItemType Directory -Force -Path $stage | Out-Null

# Never staged from the source tree: UnrealBuildTool's output, the engine's three files (they come
# from the variables above, so -WindowsFrom can never be mixed with a stale local copy), and the
# repository's own ignore rules, which would hide the DLL from the distribution branch.
$skip = '^(Binaries|Intermediate|Saved|DerivedDataCache)/|^Source/ThirdParty/BwAudioLibrary/(Win64|include)/|(^|/)\.gitignore$'
$plugins = @('BwAudio', 'BwAudioNDisplay')
foreach ($name in $plugins) {
    $root = Join-Path $src $name
    if (-not (Test-Path (Join-Path $root "$name.uplugin"))) { throw "no $name.uplugin under $root" }
    foreach ($f in Get-ChildItem $root -Recurse -File -Force) {
        $rel = $f.FullName.Substring($root.Length + 1).Replace([char]92, '/')
        if ($rel -match $skip) { continue }
        $dst = Join-Path (Join-Path $stage $name) $rel
        New-Item -ItemType Directory -Force -Path (Split-Path $dst -Parent) | Out-Null
        Copy-Item $f.FullName $dst
    }
    # Stamp the version into the STAGED descriptor, never the committed one. A targeted regex on the
    # raw text keeps the file's formatting byte for byte.
    $up = Join-Path (Join-Path $stage $name) "$name.uplugin"
    $t = [IO.File]::ReadAllText($up)
    if ($t -notmatch '"VersionName"\s*:\s*"') { throw "no VersionName to stamp in $name.uplugin" }
    [IO.File]::WriteAllText($up, ($t -replace '("VersionName"\s*:\s*")[^"]*"', ('${1}' + $Version + '"')))
}

# Every file this script WRITES gets LF line ends, whatever the checkout gave the script itself.
# A here-string carries the script file's own line ends, and those depend on core.autocrlf.
function Write-LfText([string] $Path, [string] $Text) {
    [IO.File]::WriteAllText($Path, ($Text -replace "`r`n", "`n").TrimEnd("`n") + "`n")
}

$bw = Join-Path $stage 'BwAudio'
foreach ($pair in @(@($dll, $relDll), @($lib, $relLib), @($hdr, $relHdr))) {
    $dst = Join-Path $bw $pair[1]
    New-Item -ItemType Directory -Force -Path (Split-Path $dst -Parent) | Out-Null
    Copy-Item $pair[0] $dst
}
# No .pdb: it is several times the DLL, and the engine's own release zip carries it for anyone who
# needs symbols. The other two bindings ship without theirs for the same reason.

# The companion must be OFF until a project asks for it. Unreal enables a plugin it finds in a
# project's Plugins folder unless the descriptor says otherwise, and this one depends on nDisplay:
# left on, unzipping the release would turn nDisplay on in every project that has no use for it.
$nd = [IO.File]::ReadAllText((Join-Path $stage 'BwAudioNDisplay/BwAudioNDisplay.uplugin'))
if ($nd -notmatch '"EnabledByDefault"\s*:\s*false') {
    throw "BwAudioNDisplay.uplugin must say `"EnabledByDefault`": false, or installing the zip enables nDisplay in every project"
}

# Each plugin folder gets ignore rules written for a CONSUMER's repository, which is where the folder
# lives once it is installed. A stock Unreal .gitignore ignores Binaries/ and often *.dll and *.lib,
# and that would drop the engine from the project's own repository: it builds on the machine that
# unzipped it and nowhere else. A nested .gitignore outranks the ones above it, so these rules put
# the engine's files back while UnrealBuildTool's output beside them stays ignored. They are also
# what lets the `unreal` branch carry the DLL at all.
Write-LfText (Join-Path $bw '.gitignore') @"
# UnrealBuildTool writes its output beside the plugin's sources. Ignore that, and keep the native
# engine: bw_audio.dll and bw_audio.lib are part of the plugin, and it does not build without them.
/Intermediate/
!/Binaries/
/Binaries/*
!/Binaries/ThirdParty/
!/Binaries/ThirdParty/**
!/Source/ThirdParty/BwAudioLibrary/Win64/
!/Source/ThirdParty/BwAudioLibrary/Win64/bw_audio.lib
"@
Write-LfText (Join-Path $stage 'BwAudioNDisplay/.gitignore') @"
# UnrealBuildTool writes its output beside the plugin's sources.
/Binaries/
/Intermediate/
"@

# GPLv3 travels with the binaries, same as every other artifact this repo ships. The companion is
# GPLv3 source too and can be copied without the other folder, so it carries the text as well.
Copy-Item (Join-Path $repo 'LICENSE') $bw
Copy-Item (Join-Path $repo 'THIRD_PARTY-NOTICES.md') $bw
Copy-Item (Join-Path $repo 'LICENSE') (Join-Path $stage 'BwAudioNDisplay')

# The binding README serves two readers: the plugin CONSUMER (install, the components, nDisplay,
# the coordinate seam) and the engine DEVELOPER (staging from a build, the automation suite, the
# test host). None of the developer half exists in the shipped plugin, so the staged copy drops the
# regions the source README fences in <!-- dev -->/<!-- /dev --> markers, the way the Godot pack
# does. Unbalanced markers fail the pack rather than shipping a half-stripped document.
$out = [System.Collections.Generic.List[string]]::new()
$depth = 0
foreach ($line in (Get-Content (Join-Path $src 'README.md') -Encoding UTF8)) {
    if ($line -match '^\s*<!--\s*dev\s*-->')  { $depth++; continue }
    if ($line -match '^\s*<!--\s*/dev\s*-->') { $depth--; if ($depth -lt 0) { throw "README: '<!-- /dev -->' without opener" }; continue }
    if ($depth -eq 0) { $out.Add($line) }
}
if ($depth -ne 0) { throw "README: unbalanced <!-- dev --> markers (depth $depth at EOF)" }
# Collapse the blank-line runs the removals leave behind, so the result reads as written.
Write-LfText (Join-Path $bw 'README.md') (($out -join "`n") -replace "(`n){3,}", "`n`n")

$commit = try { (& git -C $repo rev-parse HEAD).Trim() } catch { 'unknown' }
Write-LfText (Join-Path $bw 'DIST.txt') @"
bw_audio for Unreal Engine $Version
commit $commit
engine $dllVersion (bw_audio.dll, Windows x64, with Steam Audio linked statically inside it)

Install: copy BwAudio/ and BwAudioNDisplay/ into your project's Plugins folder and build the
project. Both plugins are source: Unreal compiles them with the project, so the project needs
a C++ target and Visual Studio. BwAudio is on as soon as it is there. BwAudioNDisplay is off
until you enable it (Edit > Plugins, or the Plugins list of the .uproject). Enable it in an
nDisplay project only: it turns nDisplay on. BwAudio/README.md is the manual.

Built and tested against Unreal Engine 5.8 on Windows x64. No other engine version and no other
platform has been tried.

Licensed GPLv3 (see LICENSE). bw_audio.dll links the ASIO SDK under its GPLv3 option.
Internal use is not affected. Do NOT distribute an Unreal application that contains this
DLL: GPLv3 requires the complete application to be offered under GPLv3, and the Unreal
Engine EULA does not permit that for the engine. BwAudio/README.md, "Install", has the note.
Complete corresponding source: https://github.com/aforren1/cave-audio at the commit above,
plus the ASIO SDK and Steam Audio source zips on the same release.
"@

# A README at the STAGE ROOT, beside the two plugin folders. It lands on the `unreal` distribution
# branch (publish-branch.ps1 pushes the whole stage), where it is the only thing GitHub renders.
# It does NOT enter the release zip (the archive below holds the two folders only), so an unzip
# into Plugins/ adds nothing but the plugins.
Write-LfText (Join-Path $stage 'README.md') @"
# bw_audio - Unreal Engine plugins (distribution branch)

This branch is machine-published by CI on every release tag. It holds the two Unreal plugins
WITH the native engine inside, which is deliberately not committed to ``main``, so that a
project can take them from git:

``````
git submodule add -b unreal https://github.com/aforren1/cave-audio.git Plugins/cave-audio
git -C Plugins/cave-audio checkout unreal/v<version>
``````

- ``BwAudio/``: the binding, a control client for the bw_audio spatial audio engine (a speaker
  array over ASIO, binaural headphones). Its ``README.md`` is the manual.
- ``BwAudioNDisplay/``: makes it cluster-aware under nDisplay. Off until you enable it.

Both are source plugins for Windows x64, built and tested against Unreal Engine 5.8. The project
needs a C++ target. Source, issues and releases: https://github.com/aforren1/cave-audio (branch
``main``).
"@

# ---- doc pointers -----------------------------------------------------------------------------
# The zip carries the PLUGINS, not the repo's docs/ tree, so a reference to a repo doc that survives
# into the stage points at a file the installing user does not have. Shared with the other two
# packs; see tools/dist/doc-pointers.ps1 for what it rewrites and what it refuses to let out.
& (Join-Path $repo 'tools/dist/doc-pointers.ps1') -Stage $stage -Repo $repo -Ref $commit `
    -Extensions @('.md', '.txt', '.h', '.cpp', '.cs', '.uplugin')

# ---- zip --------------------------------------------------------------------------------------
# bsdtar, NOT Compress-Archive: under Windows PowerShell 5.1 the latter writes BACKSLASH entry
# paths, which the zip spec forbids. And the one in System32 by its full path, because `tar` on
# PATH can be another program: a GNU tar from a Unix toolset has no zip writer, takes -a for a
# compression hint, and writes a tar archive under a .zip name without a word.
$tar = Join-Path $env:SystemRoot 'System32\tar.exe'
if (-not (Test-Path $tar)) {
    $onPath = Get-Command tar -ErrorAction SilentlyContinue
    if (-not $onPath) { throw "tar not found (it ships with Windows 10+ as bsdtar, in System32)." }
    $tar = $onPath.Source
}
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null
$zip = Join-Path $OutDir "bw_audio-unreal-$Version.zip"
if (Test-Path $zip) { Remove-Item -Force $zip }
& $tar -a -cf $zip -C $stage @plugins
if ($LASTEXITCODE -ne 0) { throw "tar failed" }

# Prove it, from the archive and not from the stage: it is a zip (the first two bytes), the engine
# and both descriptors are in it, and nothing UnrealBuildTool wrote came along.
$magic = [byte[]]::new(2)
$fs = [IO.File]::OpenRead($zip)
try { [void] $fs.Read($magic, 0, 2) } finally { $fs.Dispose() }
if ($magic[0] -ne 0x50 -or $magic[1] -ne 0x4B) { throw "$zip is not a zip archive: '$tar' wrote something else" }
$listing = @(& $tar -tf $zip)
if ($LASTEXITCODE -ne 0) { throw "could not list $zip" }
foreach ($need in "BwAudio/$relDll", "BwAudio/$relLib", "BwAudio/$relHdr", 'BwAudio/BwAudio.uplugin',
                  'BwAudio/.gitignore', 'BwAudio/LICENSE', 'BwAudio/README.md',
                  'BwAudioNDisplay/BwAudioNDisplay.uplugin') {
    if ($listing -notcontains $need) { throw "$need is MISSING from the zip. It would unpack into a plugin that does not build." }
}
$stray = @($listing | Where-Object { $_ -match '/Intermediate/|/Binaries/Win64/|\.pdb$' })
if ($stray.Count) { throw ("build output got into the zip:`n  " + ($stray -join "`n  ")) }

Write-Host "packed $zip ($($listing.Count) entries, $([math]::Round((Get-Item $zip).Length / 1MB, 1)) MB)"
Write-Host "stage kept at $stage (publish-branch.ps1 pushes this to the 'unreal' branch)"
Write-Host "install: unzip into <project>/Plugins"
if ($env:GITHUB_OUTPUT) { [IO.File]::AppendAllText($env:GITHUB_OUTPUT, "version=$Version`n") }
