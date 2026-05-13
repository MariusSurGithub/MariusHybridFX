param(
    [string]$LogPath = 'C:\Users\Marius\AppData\Local\FiveM\FiveM.app\plugins\MariusHybridFX.log'
)
$ErrorActionPreference = 'Stop'

# State windows (HH:MM:SS) defined as start..end in seconds-of-day.
function ToSec($h, $m, $s) { return [int]$h * 3600 + [int]$m * 60 + [int]$s }

$states = @(
    @{ name = '1.baseline';    start = (ToSec 20 45 48); end = (ToSec 20 45 59) },
    @{ name = '2.phone_open';  start = (ToSec 20 46 02); end = (ToSec 20 46 18) },
    @{ name = '3.phone_close'; start = (ToSec 20 46 22); end = (ToSec 20 46 38) },
    @{ name = '4.pause_menu';  start = (ToSec 20 46 42); end = (ToSec 20 46 58) },
    @{ name = '5.baseline2';   start = (ToSec 20 47 03); end = (ToSec 20 47 28) },
    @{ name = '6.f8_console';  start = (ToSec 20 47 32); end = (ToSec 20 47 50) }
)

# Read the log with shared access (FiveM may still be running).
$fs = [System.IO.File]::Open($LogPath, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
$sr = New-Object System.IO.StreamReader($fs)
$content = $sr.ReadToEnd()
$sr.Close(); $fs.Close()
$lines = $content -split "`n"

# Parse "frame draw stats" blocks.
$blocks = New-Object System.Collections.Generic.List[Object]
$cur = $null
foreach ($ln in $lines) {
    if ($ln -match '^\[(\d\d):(\d\d):(\d\d)\.\d+\] \[info \] \[tid=\d+\] frame draw stats: total=(\d+) uniqueVS=(\d+)') {
        if ($cur) { $blocks.Add($cur) | Out-Null }
        $sec = ToSec $matches[1] $matches[2] $matches[3]
        $cur = [PSCustomObject]@{
            sec = $sec
            ts  = ('{0}:{1}:{2}' -f $matches[1], $matches[2], $matches[3])
            total = [int]$matches[4]
            uniq  = [int]$matches[5]
            entries = New-Object System.Collections.Generic.List[Object]
        }
    } elseif ($cur -and $ln -match '^\[\d\d:\d\d:\d\d\.\d+\] \[info \] \[tid=\d+\]\s+#\d+\s+([0-9a-f]{16})\s+total=(\d+)\s+D=(\d+)\s+DI=(\d+)\s+DInst=(\d+)\s+DIInst=(\d+)') {
        $cur.entries.Add([PSCustomObject]@{
            hash = $matches[1]; total = [int]$matches[2]
            D = [int]$matches[3]; DI = [int]$matches[4]
            DInst = [int]$matches[5]; DIInst = [int]$matches[6]
        }) | Out-Null
    }
}
if ($cur) { $blocks.Add($cur) | Out-Null }
Write-Host ("Total blocks parsed: {0}" -f $blocks.Count)

# Aggregate per state.
$stateData = @{}
foreach ($st in $states) {
    $matched = @($blocks | Where-Object { $_.sec -ge $st.start -and $_.sec -le $st.end })
    Write-Host ("{0,-16} : {1} block(s)" -f $st.name, $matched.Count)
    $hashAgg = @{}
    foreach ($b in $matched) {
        foreach ($e in $b.entries) {
            if (-not $hashAgg.ContainsKey($e.hash)) {
                $hashAgg[$e.hash] = [PSCustomObject]@{ total = 0; D = 0; DI = 0; n = 0 }
            }
            $hashAgg[$e.hash].total += $e.total
            $hashAgg[$e.hash].D     += $e.D
            $hashAgg[$e.hash].DI    += $e.DI
            $hashAgg[$e.hash].n     += 1
        }
    }
    $stateData[$st.name] = $hashAgg
}

# Union of hashes.
$allHashes = New-Object System.Collections.Generic.HashSet[string]
foreach ($k in $stateData.Keys) {
    foreach ($h in $stateData[$k].Keys) { [void]$allHashes.Add($h) }
}
Write-Host ("Total unique hashes across all states: {0}" -f $allHashes.Count)

# Build rows: average per-frame draw count in each state.
$rows = New-Object System.Collections.Generic.List[Object]
$stateOrder = @('1.baseline','2.phone_open','3.phone_close','4.pause_menu','5.baseline2','6.f8_console')
foreach ($h in $allHashes) {
    $r = [ordered]@{ hash = $h }
    foreach ($s in $stateOrder) {
        if ($stateData[$s].ContainsKey($h)) {
            $a = $stateData[$s][$h]
            $r[$s] = [math]::Round($a.total / [math]::Max($a.n, 1))
        } else {
            $r[$s] = 0
        }
    }
    # Also keep D-only / DI-only signature from baseline2 (most recent calm state)
    if ($stateData['5.baseline2'].ContainsKey($h)) {
        $a = $stateData['5.baseline2'][$h]
        $r['D']  = $a.D
        $r['DI'] = $a.DI
    } else {
        $r['D'] = 0; $r['DI'] = 0
    }
    $rows.Add([PSCustomObject]$r) | Out-Null
}

$csv = 'C:\Users\Marius\Dev\MariusHybridFX\state_diff.csv'
$rows | Sort-Object -Property '5.baseline2' -Descending | Export-Csv -Path $csv -NoTypeInformation
Write-Host ("Saved CSV -> {0}" -f $csv)

# Print interesting subsets directly to console.
function FormatRow($r) {
    return ('{0}  b1={1,4}  phone={2,4}  b2={3,4}  pause={4,4}  b3={5,4}  f8={6,4}  D={7,4}  DI={8,4}' -f
        $r.hash, $r.'1.baseline', $r.'2.phone_open', $r.'3.phone_close', $r.'4.pause_menu', $r.'5.baseline2', $r.'6.f8_console', $r.'D', $r.'DI')
}

Write-Host ''
Write-Host '=== A) hashes that appear in PHONE_OPEN but NOT in baselines (NUI candidates) ==='
$phoneOnly = $rows | Where-Object {
    $_.'2.phone_open' -gt 0 -and $_.'1.baseline' -eq 0 -and $_.'3.phone_close' -eq 0 -and $_.'5.baseline2' -eq 0
}
foreach ($r in $phoneOnly | Sort-Object -Property '2.phone_open' -Descending) { Write-Host (FormatRow $r) }

Write-Host ''
Write-Host '=== B) hashes that appear in PAUSE_MENU but NOT in baselines (pause-UI candidates) ==='
$pauseOnly = $rows | Where-Object {
    $_.'4.pause_menu' -gt 0 -and $_.'1.baseline' -eq 0 -and $_.'5.baseline2' -eq 0
}
foreach ($r in $pauseOnly | Sort-Object -Property '4.pause_menu' -Descending) { Write-Host (FormatRow $r) }

Write-Host ''
Write-Host '=== C) hashes that appear in F8_CONSOLE but NOT in baselines (chat/console UI candidates) ==='
$f8Only = $rows | Where-Object {
    $_.'6.f8_console' -gt 0 -and $_.'1.baseline' -eq 0 -and $_.'5.baseline2' -eq 0
}
foreach ($r in $f8Only | Sort-Object -Property '6.f8_console' -Descending) { Write-Host (FormatRow $r) }

Write-Host ''
Write-Host '=== D) hashes present in ALL UI states (phone+pause+f8) but NOT baselines = generic NUI/CEF compositor ==='
$ui = $rows | Where-Object {
    $_.'2.phone_open' -gt 0 -and $_.'4.pause_menu' -gt 0 -and $_.'6.f8_console' -gt 0 -and
    $_.'1.baseline' -eq 0 -and $_.'5.baseline2' -eq 0
}
foreach ($r in $ui | Sort-Object -Property '2.phone_open' -Descending) { Write-Host (FormatRow $r) }

Write-Host ''
Write-Host '=== E) hashes present in ALL states (worldwide / persistent — D-only suspects = post-FX) ==='
$allStates = $rows | Where-Object {
    $_.'1.baseline' -gt 0 -and $_.'2.phone_open' -gt 0 -and $_.'3.phone_close' -gt 0 -and
    $_.'4.pause_menu' -gt 0 -and $_.'5.baseline2' -gt 0 -and $_.'6.f8_console' -gt 0 -and
    $_.D -gt 0 -and $_.DI -eq 0  # Draw-only signature
}
foreach ($r in $allStates | Sort-Object -Property '1.baseline' -Descending) { Write-Host (FormatRow $r) }

Write-Host ''
Write-Host 'Done.'
