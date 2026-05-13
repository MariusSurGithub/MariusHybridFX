$log = "$env:LOCALAPPDATA\FiveM\FiveM.app\plugins\MariusHybridFX.log"
$fs = [IO.File]::Open($log, 'Open', 'Read', 'ReadWrite')
$sr = [IO.StreamReader]::new($fs)
$content = $sr.ReadToEnd()
$sr.Close(); $fs.Close()
$lines = $content -split "`n"

$dumpStarts = @()
for ($i = 0; $i -lt $lines.Count; $i++) {
    if ($lines[$i] -match 'frame draw stats') { $dumpStarts += $i }
}

function Get-DumpRange($lines, $startIdx, $allStarts) {
    $idx = $allStarts.IndexOf($startIdx)
    $end = if ($idx + 1 -lt $allStarts.Count) { $allStarts[$idx + 1] - 1 } else { $lines.Count - 1 }
    return @{ start = $startIdx; end = $end }
}

function Get-VsEntries($lines, $start, $end) {
    $entries = @()
    $cur = $null
    for ($i = $start; $i -le $end; $i++) {
        $line = $lines[$i]
        if ($line -match '\s#\d+\s+([0-9a-f]{16})\s+total=(\d+)\s+D=(\d+) DI=(\d+) DInst=(\d+) DIInst=(\d+)\s+RT=(\d+) PS=(\d+)') {
            if ($cur) { $entries += $cur }
            $cur = [PSCustomObject]@{
                vs = $matches[1]; total = [int]$matches[2]
                d = [int]$matches[3]; di = [int]$matches[4]
                dinst = [int]$matches[5]; diinst = [int]$matches[6]
                rts = @(); pss = @()
            }
        } elseif ($line -match '\s+RT\s+(.+?)$' -and $cur) {
            $cur.rts += $matches[1].Trim()
        } elseif ($line -match '\s+PS\s+([0-9a-f]{16})' -and $cur) {
            $cur.pss += $matches[1]
        }
    }
    if ($cur) { $entries += $cur }
    return $entries
}

# Aggregate ALL late dumps (last 3) for stable per-PS draw-count averaging.
$lateDumps = $dumpStarts | Select-Object -Last 3
$psStats = @{}
foreach ($s in $lateDumps) {
    $r = Get-DumpRange $lines $s $dumpStarts
    $entries = Get-VsEntries $lines $r.start $r.end
    foreach ($e in $entries) {
        # Only consider compositor-shaped entries.
        if ($e.d -le 0) { continue }
        if ($e.rts.Count -eq 0) { continue }
        $rt = $e.rts[0]
        # Accept BGRA8 / RGBA8 fullscreen-ish quads with single RT, no DSV.
        if (-not ($rt -match 'BGRA8\s+numRT=1\s+DSV=0' -or $rt -match 'RGBA8\s+numRT=1\s+DSV=0')) { continue }
        # Distribute the entry's D-count to each PS it pairs with.
        if ($e.pss.Count -eq 0) { continue }
        $perPS = [int]([math]::Floor($e.d / $e.pss.Count))
        foreach ($p in $e.pss) {
            if (-not $psStats.ContainsKey($p)) {
                $psStats[$p] = [PSCustomObject]@{ ps = $p; total_d = 0; rt = $rt; vs = $e.vs; appearances = 0 }
            }
            $psStats[$p].total_d += $perPS
            $psStats[$p].appearances += 1
        }
    }
}

# Average across the 3 late dumps and show by descending total.
Write-Host "=== Compositor-shaped PS hashes from late dumps (sorted by total D-draws) ==="
Write-Host "    PS hash             total_D   draws/dump  RT signature"
$psStats.Values | Sort-Object total_d -Descending | ForEach-Object {
    $avg = [int]($_.total_d / [Math]::Max(1, $_.appearances))
    Write-Host ("    {0}  {1,8}  {2,10}  {3}" -f $_.ps, $_.total_d, $avg, $_.rt)
}
Write-Host ""

# Also show comparison: which compositor PS appear in BOTH early and late?
Write-Host "=== Same shaders, but checking if they're stable across early dumps too ==="
$earlyDumps = $dumpStarts | Select-Object -Last 6 | Select-Object -First 3
$earlyPS = @{}
foreach ($s in $earlyDumps) {
    $r = Get-DumpRange $lines $s $dumpStarts
    foreach ($e in (Get-VsEntries $lines $r.start $r.end)) {
        foreach ($p in $e.pss) { $earlyPS[$p] = $true }
    }
}
foreach ($k in ($psStats.Keys | Sort-Object)) {
    $isInEarly = if ($earlyPS.ContainsKey($k)) { "YES" } else { "NO " }
    Write-Host ("    in_early=$isInEarly  PS $k")
}
