# Analyze the log: find dumps after the new DLL was loaded (01:01:41)
# and identify PS hashes that appear in the latest dump (phone open)
# but not in the earlier dumps (phone closed).
$log = "$env:LOCALAPPDATA\FiveM\FiveM.app\plugins\MariusHybridFX.log"
$fs = [IO.File]::Open($log, 'Open', 'Read', 'ReadWrite')
$sr = [IO.StreamReader]::new($fs)
$content = $sr.ReadToEnd()
$sr.Close(); $fs.Close()
$lines = $content -split "`n"

# Find dump start markers. Each dump starts with "frame draw stats:"
$dumpStarts = @()
for ($i = 0; $i -lt $lines.Count; $i++) {
    if ($lines[$i] -match 'frame draw stats') {
        $dumpStarts += $i
    }
}
Write-Host "Total dumps in log: $($dumpStarts.Count)"

# Filter to dumps that occurred AFTER the new DLL was loaded.
# Look for the most recent "[ DXGI proxy" or similar startup banner OR
# just take the last 5 dumps which should all be from this fresh session.
$recent = $dumpStarts | Select-Object -Last 6
Write-Host "Last 6 dumps at lines: $($recent -join ', ')"
Write-Host ""

function Get-DumpRange($lines, $startIdx, $allStarts) {
    $idx = $allStarts.IndexOf($startIdx)
    $end = if ($idx + 1 -lt $allStarts.Count) { $allStarts[$idx + 1] - 1 } else { $lines.Count - 1 }
    return @{ start = $startIdx; end = $end }
}

function Get-Hashes($lines, $start, $end) {
    $vs = @{}
    $ps = @{}
    $rt = @{}
    for ($i = $start; $i -le $end; $i++) {
        $line = $lines[$i]
        if ($line -match '\s#\d+\s+([0-9a-f]{16})\s+total=(\d+)') {
            $vs[$matches[1]] = [int]$matches[2]
        }
        if ($line -match '\s+PS\s+([0-9a-f]{16})') {
            $ps[$matches[1]] = $true
        }
        if ($line -match '\s+RT\s+(\d+x\d+\s+\S+\s+numRT=\d+\s+DSV=\d+)') {
            $rt[$matches[1]] = $true
        }
    }
    return @{ vs = $vs; ps = $ps; rt = $rt }
}

# Print summary of each dump
Write-Host "=== Per-dump summary ==="
for ($k = 0; $k -lt $recent.Count; $k++) {
    $r = Get-DumpRange $lines $recent[$k] $dumpStarts
    $h = Get-Hashes $lines $r.start $r.end
    Write-Host ("Dump #{0}  line={1}  uniqueVS={2}  uniquePS={3}  uniqueRT={4}  ts={5}" -f $k, $r.start, $h.vs.Count, $h.ps.Count, $h.rt.Count, ($lines[$r.start] -replace '.*?\[(\d+:\d+:\d+\.\d+).*', '$1'))
}
Write-Host ""

# Take last dump as "phone open" (it should be the most recent activity).
# Take dump #0 from $recent (the earliest in our sample) as "baseline".
$lastR = Get-DumpRange $lines $recent[-1] $dumpStarts
$baseR = Get-DumpRange $lines $recent[0]  $dumpStarts

$last = Get-Hashes $lines $lastR.start $lastR.end
$base = Get-Hashes $lines $baseR.start $baseR.end

Write-Host "=== PS hashes in LAST dump but NOT in baseline ==="
$newPS = @()
foreach ($k in $last.ps.Keys) { if (-not $base.ps.ContainsKey($k)) { $newPS += $k } }
$newPS | Sort-Object | ForEach-Object { Write-Host "  PS $_" }
Write-Host ("(total {0} new PS)" -f $newPS.Count)
Write-Host ""

Write-Host "=== VS hashes in LAST dump but NOT in baseline (with last-frame draw count) ==="
$newVS = @()
foreach ($k in $last.vs.Keys) { if (-not $base.vs.ContainsKey($k)) { $newVS += [PSCustomObject]@{ hash = $k; total = $last.vs[$k] } } }
$newVS | Sort-Object total -Descending | ForEach-Object { Write-Host ("  VS {0}  total={1}" -f $_.hash, $_.total) }
Write-Host ("(total {0} new VS)" -f $newVS.Count)
Write-Host ""

Write-Host "=== RT signatures in LAST dump but NOT in baseline ==="
$newRT = @()
foreach ($k in $last.rt.Keys) { if (-not $base.rt.ContainsKey($k)) { $newRT += $k } }
$newRT | Sort-Object | ForEach-Object { Write-Host "  RT $_" }
Write-Host ("(total {0} new RT)" -f $newRT.Count)
Write-Host ""

# Also dump full last dump for inspection.
Write-Host "=== FULL LAST DUMP (likely phone visible) ==="
for ($i = $lastR.start; $i -le $lastR.end -and $i -le $lastR.start + 250; $i++) {
    Write-Host $lines[$i]
}
