# deploy.ps1 — copy the freshly built MariusHybridFX.asi into FiveM/plugins.
#
# Usage:  powershell -File .\deploy.ps1
#         (or pwsh on PowerShell 7)
# Adds:   -Config <Release|Debug>   (default Release)
#         -Watch                     keep running and redeploy on rebuild

[CmdletBinding()]
param(
    [ValidateSet('Release','Debug')]
    [string]$Config = 'Release',
    [switch]$Watch
)

$ErrorActionPreference = 'Stop'

$src = Join-Path $PSScriptRoot "build\$Config\dxgi.dll"
$dst = Join-Path $env:LOCALAPPDATA 'FiveM\FiveM.app\plugins\dxgi.dll'

function Deploy-Once {
    if (-not (Test-Path $src)) {
        Write-Host "[!] Build artefact missing: $src" -ForegroundColor Red
        Write-Host "    Run: cmake --build build --config $Config" -ForegroundColor Yellow
        return $false
    }
    try {
        Copy-Item -Path $src -Destination $dst -Force
        $size = (Get-Item $dst).Length
        Write-Host "[OK] Deployed $size bytes -> $dst" -ForegroundColor Green
        return $true
    } catch {
        Write-Host "[ERR] $_" -ForegroundColor Red
        Write-Host "      FiveM is probably running and holds the file. Close it first." -ForegroundColor Yellow
        return $false
    }
}

if (-not $Watch) {
    if (-not (Deploy-Once)) { exit 1 }
    exit 0
}

Write-Host "[watch] $src  -->  $dst"
$lastWrite = (Get-Item $src -ErrorAction SilentlyContinue).LastWriteTimeUtc
Deploy-Once | Out-Null
while ($true) {
    Start-Sleep -Seconds 1
    $now = (Get-Item $src -ErrorAction SilentlyContinue).LastWriteTimeUtc
    if ($now -and $now -ne $lastWrite) {
        $lastWrite = $now
        Deploy-Once | Out-Null
    }
}
