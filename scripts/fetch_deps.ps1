param(
    [switch]$Force
)

$ErrorActionPreference = "Stop"
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$ProjectRoot = Split-Path -Parent $PSScriptRoot
$DepsDir = Join-Path $ProjectRoot "deps"
$TempDir = Join-Path $DepsDir "_tmp"

New-Item -ItemType Directory -Force -Path $DepsDir | Out-Null
New-Item -ItemType Directory -Force -Path $TempDir | Out-Null

function Get-SevenZip {
    $cmd = Get-Command 7z -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    $default7z = "C:\Program Files\7-Zip\7z.exe"
    if (Test-Path $default7z) { return $default7z }
    $default7z86 = "C:\Program Files (x86)\7-Zip\7z.exe"
    if (Test-Path $default7z86) { return $default7z86 }
    return $null
}

# 1. FFmpeg LGPL shared build
$FfmpegDir = Join-Path $DepsDir "ffmpeg"
$FfmpegLibCheck = Join-Path $FfmpegDir "lib\avformat.lib"
$FfmpegHeaderCheck = Join-Path $FfmpegDir "include\libavformat\avformat.h"

if ($Force -or -not (Test-Path $FfmpegLibCheck) -or -not (Test-Path $FfmpegHeaderCheck)) {
    Write-Host "[fetch_deps] Downloading FFmpeg LGPL shared build..."
    $ffmpegUrl = "https://github.com/BtbN/FFmpeg-Builds/releases/download/latest/ffmpeg-master-latest-win64-lgpl-shared.zip"
    $ffmpegZip = Join-Path $TempDir "ffmpeg.zip"
    $ffmpegExtract = Join-Path $TempDir "ffmpeg_extract"

    if (Test-Path $ffmpegExtract) { Remove-Item -Recurse -Force $ffmpegExtract }
    if (Test-Path $FfmpegDir) { Remove-Item -Recurse -Force $FfmpegDir }

    Invoke-WebRequest -Uri $ffmpegUrl -OutFile $ffmpegZip -UseBasicParsing
    Expand-Archive -Path $ffmpegZip -DestinationPath $ffmpegExtract -Force

    $topDir = Get-ChildItem -Path $ffmpegExtract -Directory | Select-Object -First 1
    if (-not $topDir) {
        throw "FFmpeg archive did not contain an expected top-level directory."
    }

    New-Item -ItemType Directory -Force -Path $FfmpegDir | Out-Null
    foreach ($sub in @("include", "lib", "bin")) {
        $src = Join-Path $topDir.FullName $sub
        if (Test-Path $src) {
            Move-Item -Path $src -Destination (Join-Path $FfmpegDir $sub) -Force
        }
    }
    $licenseSrc = Join-Path $topDir.FullName "LICENSE.txt"
    if (Test-Path $licenseSrc) {
        Copy-Item -Path $licenseSrc -Destination (Join-Path $FfmpegDir "LICENSE.txt") -Force
    }

    if (-not (Test-Path $FfmpegLibCheck) -or -not (Test-Path $FfmpegHeaderCheck)) {
        throw "FFmpeg extraction succeeded but expected files were missing ($FfmpegLibCheck, $FfmpegHeaderCheck)."
    }
    Write-Host "[fetch_deps] FFmpeg ready at $FfmpegDir"
} else {
    Write-Host "[fetch_deps] FFmpeg already present, skipping."
}

# 2. libmpv LGPL dev build
$MpvDir = Join-Path $DepsDir "mpv"
$MpvHeaderCheck = Join-Path $MpvDir "include\mpv\client.h"
$MpvDllCheck = Join-Path $MpvDir "bin\libmpv-2.dll"

if ($Force -or -not (Test-Path $MpvHeaderCheck) -or -not (Test-Path $MpvDllCheck)) {
    Write-Host "[fetch_deps] Querying GitHub API for latest libmpv LGPL dev build..."
    $headers = @{ "User-Agent" = "NVClip-Build" }
    if ($env:GITHUB_TOKEN -and $env:GITHUB_TOKEN.Trim().Length -gt 0) {
        $headers["Authorization"] = "Bearer $($env:GITHUB_TOKEN)"
    }
    $release = Invoke-RestMethod -Uri "https://api.github.com/repos/zhongfly/mpv-winbuild/releases/latest" -Headers $headers -UseBasicParsing
    $candidates = @($release.assets | Where-Object { $_.name -like "mpv-dev-lgpl-x86_64-*.7z" })
    if ($candidates.Count -eq 0) {
        throw "Could not find an asset matching mpv-dev-lgpl-x86_64-*.7z in zhongfly/mpv-winbuild latest release."
    }
    $asset = $candidates | Where-Object { $_.name -notlike "*-v3-*" } | Select-Object -First 1
    if (-not $asset) {
        $asset = $candidates | Select-Object -First 1
    }

    Write-Host "[fetch_deps] Downloading $($asset.name)..."
    $mpvArchive = Join-Path $TempDir $asset.name
    $mpvExtract = Join-Path $TempDir "mpv_extract"

    if (Test-Path $mpvExtract) { Remove-Item -Recurse -Force $mpvExtract }
    if (Test-Path $MpvDir) { Remove-Item -Recurse -Force $MpvDir }
    New-Item -ItemType Directory -Force -Path $mpvExtract | Out-Null

    Invoke-WebRequest -Uri $asset.browser_download_url -OutFile $mpvArchive -UseBasicParsing

    $sevenZip = Get-SevenZip
    if ($sevenZip) {
        & $sevenZip x $mpvArchive "-o$mpvExtract" -y | Out-Null
        if ($LASTEXITCODE -ne 0) {
            throw "7-Zip failed to extract $mpvArchive (exit code $LASTEXITCODE)."
        }
    } else {
        & tar.exe -xf $mpvArchive -C $mpvExtract
        if ($LASTEXITCODE -ne 0) {
            throw "tar.exe failed to extract $mpvArchive (exit code $LASTEXITCODE). Install 7-Zip and retry."
        }
    }

    $mpvIncludeDir = Get-ChildItem -Path $mpvExtract -Recurse -Directory | Where-Object { $_.Name -eq "mpv" -and $_.Parent.Name -eq "include" } | Select-Object -First 1
    $mpvDllFile = Get-ChildItem -Path $mpvExtract -Recurse -File -Filter "libmpv-2.dll" | Select-Object -First 1

    if (-not $mpvIncludeDir) {
        throw "Could not locate include/mpv directory inside $($asset.name)."
    }
    if (-not $mpvDllFile) {
        throw "Could not locate libmpv-2.dll inside $($asset.name)."
    }

    $destIncludeMpv = Join-Path $MpvDir "include\mpv"
    $destBin = Join-Path $MpvDir "bin"
    New-Item -ItemType Directory -Force -Path $destIncludeMpv | Out-Null
    New-Item -ItemType Directory -Force -Path $destBin | Out-Null

    Copy-Item -Path (Join-Path $mpvIncludeDir.FullName "*") -Destination $destIncludeMpv -Recurse -Force
    Copy-Item -Path $mpvDllFile.FullName -Destination (Join-Path $destBin "libmpv-2.dll") -Force

    if (-not (Test-Path $MpvHeaderCheck) -or -not (Test-Path $MpvDllCheck)) {
        throw "libmpv extraction succeeded but expected files were missing ($MpvHeaderCheck, $MpvDllCheck)."
    }
    Write-Host "[fetch_deps] libmpv ready at $MpvDir"
} else {
    Write-Host "[fetch_deps] libmpv already present, skipping."
}

# 3. Microsoft VC++ Redistributable (x64)
$RedistDir = Join-Path $DepsDir "redist"
$RedistExe = Join-Path $RedistDir "vc_redist.x64.exe"

if ($Force -or -not (Test-Path $RedistExe)) {
    Write-Host "[fetch_deps] Downloading Microsoft VC++ Redistributable (x64)..."
    New-Item -ItemType Directory -Force -Path $RedistDir | Out-Null
    Invoke-WebRequest -Uri "https://aka.ms/vs/17/release/vc_redist.x64.exe" -OutFile $RedistExe -UseBasicParsing
    if (-not (Test-Path $RedistExe) -or ((Get-Item $RedistExe).Length -lt 1000000)) {
        throw "Downloaded vc_redist.x64.exe appears invalid or incomplete."
    }
    Write-Host "[fetch_deps] vc_redist.x64.exe ready at $RedistExe"
} else {
    Write-Host "[fetch_deps] vc_redist.x64.exe already present, skipping."
}

# Cleanup temporary downloads
if (Test-Path $TempDir) {
    Remove-Item -Recurse -Force $TempDir
}

Write-Host ""
Write-Host "[fetch_deps] All dependencies verified:"
Write-Host "  FFmpeg include : $(Join-Path $FfmpegDir 'include')"
Write-Host "  FFmpeg lib     : $(Join-Path $FfmpegDir 'lib')"
Write-Host "  FFmpeg bin     : $(Join-Path $FfmpegDir 'bin')"
Write-Host "  libmpv header  : $MpvHeaderCheck"
Write-Host "  libmpv DLL     : $MpvDllCheck"
Write-Host "  VC++ Redist    : $RedistExe"
