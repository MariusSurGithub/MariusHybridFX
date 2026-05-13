# Analyze the most recent dump cycles to find PS hashes that appear now
# (phone open) vs several cycles earlier (phone closed).
$log = "$env:LOCALAPPDATA\FiveM\FiveM.app\plugins\MariusHybridFX.log"
$fs = [IO.File]::Open($log, 'Open', 'Read', 'ReadWrite')
$sr = [IO.StreamReader]::new($fs)
$content = $sr.ReadToEnd()
$sr.Close(); $fs.Close()
$lines = $content -split "`n"

# Find all dump start markers. Frame tracker prints something like
# "frame #NNNN : ... unique VS" at the beginning of a dump cycle.
$dumpStarts = @()
for ($i = 0; $i -lt $lines.Count; $i++) {
    if ($lines[$i] -match 'frame #\d+.*unique VS') {
        $dumpStarts += $i
    }
}
if ($dumpStarts.Count -lt 2) {
    Write-Host "Not enough dumps in log to compare (need at least 2)."
    exit
}

Write-Host "Total dumps found: $($dumpStarts.Count)"

# Use the very last dump as "phone open" state.
$lastDumpStart = $dumpStarts[-1]
$lastDumpEnd = $lines.Count - 1

# Use a dump from several cycles earlier as "baseline" (phone closed).
# Grab one from the middle of the log if possible.
$baselineIdx = [Math]::Max(0, $dumpStarts.Count - 8)
$baselineDumpStart = $dumpStarts[$baselineIdx]
$baselineDumpEnd = if ($baselineIdx + 1 -lt $dumpStarts.Count) { $dumpStarts[$baselineIdx + 1] - 1 } else { $lines.Count - 1 }

Write-Host "Baseline dump: lines $baselineDumpStart..$baselineDumpEnd  ($($lines[$baselineDumpStart]))"
Write-Host "Current dump:  lines $lastDumpStart..$lastDumpEnd  ($($lines[$lastDumpStart]))"
Write-Host ""

function Get-Hashes($lines, $start, $end) {
    $vs = @{}
    $ps = @{}
    $rt = @{}
    for ($i = $start; $i -le $end; $i++) {
        $line = $lines[$i]
        # VS line: "  #NN  <hash16>  total=..."
        if ($line -match '\s#\d+\s+([0-9a-f]{16})\s+total=') {
            $vs[$matches[1]] = $true
        }
        # PS line: "      PS <hash16>"
        if ($line -match '\s+PS\s+([0-9a-f]{16})') {
            $ps[$matches[1]] = $true
        }
        # RT line: "      RT WIDTHxHEIGHT FMT  numRT=N DSV=X"
        if ($line -match '\s+RT\s+(\d+x\d+\s+\S+\s+numRT=\d+\s+DSV=\d+)') {
            $rt[$matches[1]] = $true
        }
    }
    return @{ vs = $vs; ps = $ps; rt = $rt }
}

$before = Get-Hashes $lines $baselineDumpStart $baselineDumpEnd
$after  = Get-Hashes $lines $lastDumpStart    $lastDumpEnd

Write-Host "=== NEW PS hashes (appear in current, not in baseline) ==="
$newPS = @()
foreach ($k in $after.ps.Keys) { if (-not $before.ps.ContainsKey($k)) { $newPS += $k } }
$newPS | Sort-Object | ForEach-Object { Write-Host "  PS $_" }
Write-Host "(total $($newPS.Count))"
Write-Host ""

Write-Host "=== NEW VS hashes ==="
$newVS = @()
foreach ($k in $after.vs.Keys) { if (-not $before.vs.ContainsKey($k)) { $newVS += $k } }
$newVS | Sort-Object | ForEach-Object { Write-Host "  VS $_" }
Write-Host "(total $($newVS.Count))"
Write-Host ""

Write-Host "=== NEW RT signatures ==="
$newRT = @()
foreach ($k in $after.rt.Keys) { if (-not $before.rt.ContainsKey($k)) { $newRT += $k } }
$newRT | Sort-Object | ForEach-Object { Write-Host "  RT $_" }
Write-Host "(total $($newRT.Count))"

# Also show the very last dump in full so we can spot the pattern.
Write-Host ""
Write-Host "=== LAST DUMP (phone open) ==="
for ($i = $lastDumpStart; $i -le [Math]::Min($lastDumpStart + 200, $lastDumpEnd); $i++) {
    Write-Host $lines[$i]
}
