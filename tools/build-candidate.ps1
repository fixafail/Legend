# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
# Provenance: LEGEND-FAC-ORIG-2026
# Repository: https://github.com/fixafail/Legend
# Community:  https://fluxer.fixafail.dev/
# Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
# please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.

<#
.SYNOPSIS
    Builds Legend[FAC] (Release) and atomically updates the live play/candidate
    folder (default: I:\1-gta6xbox\Legend-dist) with the fresh EXE and the full,
    SHA-256-verified shader-replace tree — without ever touching saves (data\),
    shader cache (cache\), controls.ini, legend-launcher.json, or logs\.

.EXAMPLE
    .\tools\build-candidate.ps1
    Builds larp + Legend-FAC (Release) and updates I:\1-gta6xbox\Legend-dist.

.EXAMPLE
    .\tools\build-candidate.ps1 -SkipBuild
    Skips cargo build and syncs from the current target\ build outputs.

.EXAMPLE
    .\tools\build-candidate.ps1 -FromPrebuilt I:\1-gta6xbox\legend-run\reports\v032-shader-fidelity\Final
    Syncs from an already-verified prebuilt folder without invoking cargo.
#>
[CmdletBinding()]
param(
    [string]$TargetDir = "I:\1-gta6xbox\Legend-dist",
    [switch]$SkipBuild,
    [string]$FromPrebuilt = "",
    [switch]$IncludeDevExe
)

Set-StrictMode -Version Latest
$ErrorActionPreference = "Stop"

$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path

function Fail([string]$Message) {
    Write-Error $Message
    exit 1
}

function Assert-NotRunning {
    $running = Get-Process -ErrorAction SilentlyContinue | Where-Object {
        $_.ProcessName -in @("Legend-FAC", "Legend-FAC-dev", "larp", "game_scarlett_master")
    }
    if ($running) {
        $names = ($running | ForEach-Object { "$($_.ProcessName) (PID $($_.Id))" }) -join ", "
        Fail "Cannot update candidate while game/launcher is running: $names. Close it first."
    }
}

function Get-DirectoryTreeHashes([string]$RootPath) {
    $map = @{}
    $rootNorm = (Resolve-Path $RootPath).Path.TrimEnd('\')
    Get-ChildItem -LiteralPath $rootNorm -Recurse -File | ForEach-Object {
        $rel = $_.FullName.Substring($rootNorm.Length + 1).Replace('\', '/')
        $map[$rel] = (Get-FileHash -LiteralPath $_.FullName -Algorithm SHA256).Hash
    }
    return $map
}

function Swap-ShaderReplaceTree([string]$SourceDir, [string]$DestParent, [bool]$UseReleaseScript) {
    $tempParent = Join-Path $DestParent ".shader-replace-staging"
    if (Test-Path -LiteralPath $tempParent) {
        Remove-Item -LiteralPath $tempParent -Recurse -Force
    }
    New-Item -ItemType Directory -Path $tempParent -Force | Out-Null

    try {
        $stagedTree = Join-Path $tempParent "shader-replace"
        if ($UseReleaseScript) {
            $scriptPath = Join-Path $RepoRoot "tools\release_shader_replace.py"
            & python -B $scriptPath stage $tempParent
            if ($LASTEXITCODE -ne 0) {
                Fail "release_shader_replace.py stage failed with exit code $LASTEXITCODE"
            }
            $count = (Get-ChildItem -LiteralPath $stagedTree -Recurse -File).Count
        } else {
            if (-not (Test-Path -LiteralPath $SourceDir -PathType Container)) {
                Fail "Source shader-replace directory not found: $SourceDir"
            }
            Copy-Item -LiteralPath $SourceDir -Destination $stagedTree -Recurse -Force
            $srcHashes = Get-DirectoryTreeHashes $SourceDir
            $dstHashes = Get-DirectoryTreeHashes $stagedTree
            if ($srcHashes.Count -eq 0) {
                Fail "Source shader-replace directory is empty: $SourceDir"
            }
            if ($srcHashes.Count -ne $dstHashes.Count) {
                Fail "Shader file count mismatch: source=$($srcHashes.Count), staged=$($dstHashes.Count)"
            }
            foreach ($k in $srcHashes.Keys) {
                if (-not $dstHashes.ContainsKey($k) -or $dstHashes[$k] -ne $srcHashes[$k]) {
                    Fail "SHA-256 verification failed for shader-replace/$k"
                }
            }
            $count = $dstHashes.Count
        }

        $finalTree = Join-Path $DestParent "shader-replace"
        $backupTree = Join-Path $DestParent ".shader-replace-old"
        if (Test-Path -LiteralPath $backupTree) {
            Remove-Item -LiteralPath $backupTree -Recurse -Force
        }
        if (Test-Path -LiteralPath $finalTree) {
            Move-Item -LiteralPath $finalTree -Destination $backupTree
        }
        Move-Item -LiteralPath $stagedTree -Destination $finalTree
        if (Test-Path -LiteralPath $backupTree) {
            Remove-Item -LiteralPath $backupTree -Recurse -Force
        }
        return $count
    } finally {
        if (Test-Path -LiteralPath $tempParent) {
            Remove-Item -LiteralPath $tempParent -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

Assert-NotRunning

if (-not (Test-Path -LiteralPath $TargetDir -PathType Container)) {
    New-Item -ItemType Directory -Path $TargetDir -Force | Out-Null
}
$TargetDir = (Resolve-Path $TargetDir).Path

$useReleaseScript = $false
$sourceExe = ""
$sourceShaderDir = ""
$sourceLabel = ""

if ($FromPrebuilt -ne "") {
    $prebuilt = (Resolve-Path $FromPrebuilt).Path
    $sourceExe = Join-Path $prebuilt "Legend-FAC.exe"
    $sourceShaderDir = Join-Path $prebuilt "shader-replace"
    $sourceLabel = "prebuilt: $prebuilt"
    if (-not (Test-Path -LiteralPath $sourceExe -PathType Leaf)) {
        Fail "Prebuilt Legend-FAC.exe not found at $sourceExe"
    }
} else {
    Push-Location $RepoRoot
    try {
        if (-not $SkipBuild) {
            Write-Host "[1/4] Building larp (release + replacement shaders)..." -ForegroundColor Cyan
            & cargo build --release -p larp
            if ($LASTEXITCODE -ne 0) { Fail "cargo build --release -p larp failed" }

            Write-Host "[2/4] Building Legend-FAC.exe (release)..." -ForegroundColor Cyan
            & cargo build --release -p legend-launcher --bin Legend-FAC
            if ($LASTEXITCODE -ne 0) { Fail "cargo build --release -p legend-launcher failed" }
        }
        $sourceExe = Join-Path $RepoRoot "target\release\Legend-FAC.exe"
        $sourceShaderDir = Join-Path $RepoRoot "target\shader-replace"
        $useReleaseScript = $true
        $sourceLabel = "cargo build (target\release)"
        if (-not (Test-Path -LiteralPath $sourceExe -PathType Leaf)) {
            Fail "Built Legend-FAC.exe not found at $sourceExe"
        }
    } finally {
        Pop-Location
    }
}

Write-Host "[3/4] Staging and verifying shader-replace tree..." -ForegroundColor Cyan
$shaderCount = Swap-ShaderReplaceTree -SourceDir $sourceShaderDir -DestParent $TargetDir -UseReleaseScript $useReleaseScript

# The looks for F10's "Color & LUT" tab. (One built before there were any has none.)
$lutSource = if ($FromPrebuilt -ne "") { Join-Path $prebuilt "luts" } else { Join-Path $RepoRoot "luts" }
$looks = @(Get-ChildItem -LiteralPath $lutSource -Filter "*.cube" -File -ErrorAction SilentlyContinue)
if ($FromPrebuilt -eq "" -and $looks.Count -lt 10) {
    Fail "Color looks are missing: $($looks.Count) of 10 files in $lutSource"
}
if ($looks.Count -eq 0) {
    Write-Warning "The prebuilt folder has no color looks (luts): F10's LUT list will be empty."
}

Write-Host "[4/4] Updating Legend-FAC.exe (preserving data\, cache\, controls.ini, settings)..." -ForegroundColor Cyan
$destExe = Join-Path $TargetDir "Legend-FAC.exe"
$tmpExe = Join-Path $TargetDir "Legend-FAC.exe.tmp"
Copy-Item -LiteralPath $sourceExe -Destination $tmpExe -Force
$srcHash = (Get-FileHash -LiteralPath $sourceExe -Algorithm SHA256).Hash
$tmpHash = (Get-FileHash -LiteralPath $tmpExe -Algorithm SHA256).Hash
if ($srcHash -ne $tmpHash) {
    Remove-Item -LiteralPath $tmpExe -Force -ErrorAction SilentlyContinue
    Fail "EXE copy SHA-256 mismatch!"
}
Move-Item -LiteralPath $tmpExe -Destination $destExe -Force

# One's own .cube files in the folder stay.
$lutCount = 0
if ($looks.Count -gt 0) {
    $lutTarget = Join-Path $TargetDir "luts"
    New-Item -ItemType Directory -Path $lutTarget -Force | Out-Null
    foreach ($look in $looks) {
        $copy = Join-Path $lutTarget $look.Name
        Copy-Item -LiteralPath $look.FullName -Destination $copy -Force
        if ((Get-FileHash -LiteralPath $copy -Algorithm SHA256).Hash -ne (Get-FileHash -LiteralPath $look.FullName -Algorithm SHA256).Hash) {
            Fail "SHA-256 verification failed for luts/$($look.Name)"
        }
        $lutCount++
    }
}

$licenseSrc = Join-Path $RepoRoot "LICENSE"
if (Test-Path -LiteralPath $licenseSrc -PathType Leaf) {
    Copy-Item -LiteralPath $licenseSrc -Destination (Join-Path $TargetDir "LICENSE") -Force
}

if ($IncludeDevExe) {
    $devSrc = Join-Path $RepoRoot "target\release\Legend-FAC-dev.exe"
    if (Test-Path -LiteralPath $devSrc -PathType Leaf) {
        Copy-Item -LiteralPath $devSrc -Destination (Join-Path $TargetDir "Legend-FAC-dev.exe") -Force
    }
}

# Verify required runtime files (warn only, never overwrite user runtime DLLs unless missing)
$requiredRuntime = @(
    "SDL3.dll",
    "D3D12\D3D12Core.dll",
    "dlss\nvngx_dlss.dll",
    "fsr",
    "streamline"
)
$missingRuntime = @()
foreach ($rel in $requiredRuntime) {
    if (-not (Test-Path -LiteralPath (Join-Path $TargetDir $rel))) {
        $missingRuntime += $rel
    }
}

$branch = (& git -C $RepoRoot rev-parse --abbrev-ref HEAD 2>$null)
$commit = (& git -C $RepoRoot rev-parse HEAD 2>$null)
$shortCommit = (& git -C $RepoRoot rev-parse --short HEAD 2>$null)
$subject = (& git -C $RepoRoot log -1 --format="%s" HEAD 2>$null)
$timestamp = Get-Date -Format "yyyy-MM-dd HH:mm:ss zzz"

$manifestText = @"
Legend[FAC] Live Candidate Build Info
=====================================
Updated:        $timestamp
Branch:         $branch
Commit:         $commit ($shortCommit)
Subject:        $subject
Source:         $sourceLabel
Legend-FAC.exe: $srcHash
shader-replace: $shaderCount files (SHA-256 verified)
luts:           $lutCount files (SHA-256 verified)
Preserved:      data\, cache\, controls.ini, legend-launcher.json, logs\
"@
Set-Content -LiteralPath (Join-Path $TargetDir "BUILD_CANDIDATE.txt") -Value $manifestText -Encoding UTF8

Write-Host ""
Write-Host "Candidate updated cleanly: $TargetDir" -ForegroundColor Green
Write-Host "  Commit:         $shortCommit ($branch)"
Write-Host "  Legend-FAC.exe: $srcHash"
Write-Host "  shader-replace: $shaderCount verified files"
Write-Host "  luts:           $lutCount verified files"
if ($missingRuntime.Count -gt 0) {
    Write-Warning ("Missing runtime entries in target: " + ($missingRuntime -join ", "))
}
