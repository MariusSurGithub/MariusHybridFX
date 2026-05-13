# Smarter NUI diff: find shaders that appear in dumps #3..#5 (assumed phone open)
# but in NONE of dumps #0..#2 (assumed phone closed). Also flag NUI-shaped
# entries (small total, D>0, numRT=1, DSV=0, BGRA8/RGBA8).
$log = "$env:LOCALAPPDATA\FiveM\FiveM.app\plugins\MariusHybridFX.log"
$fs = [IO.File]::Open($log, 'Open', 'Read', 'ReadWrite')
$sr = [IO.StreamReader]::new($fs)
$content = $sr.ReadToEnd()
$sr.Close(); $fs.Close()
$lines = $content -split "`n"

$dumpStarts = @()
for ($i = 0; $i -lt $lines.Count; $i++) {
    if ($lines[$i] -match 'frame draw stats') {
        $dumpStarts += $i
    }
}
$recent = $dumpStarts | Select-Object -Last 6

function Get-DumpRange($lines, $startIdx, $allStarts) {
    $idx = $allStarts.IndexOf($startIdx)
    $end = if ($idx + 1 -lt $allStarts.Count) { $allStarts[$idx + 1] - 1 } else { $lines.Count - 1 }
    return @{ start = $startIdx; end = $end }
}

# Parse a dump into a list of VS entries with their attached PS/RT details.
function Get-VsEntries($lines, $start, $end) {
    $entries = @()
    $cur = $null
    for ($i = $start; $i -le $end; $i++) {
        $line = $lines[$i]
        if ($line -match '\s#\d+\s+([0-9a-f]{16})\s+total=(\d+)\s+D=(\d+) DI=(\d+) DInst=(\d+) DIInst=(\d+)\s+RT=(\d+) PS=(\d+)') {
            if ($cur) { $entries += $cur }
            $cur = [PSCustomObject]@{
                vs = $matches[1]
                total = [int]$matches[2]
                d = [int]$matches[3]; di = [int]$matches[4]; dinst = [int]$matches[5]; diinst = [int]$matches[6]
                rt_count = [int]$matches[7]; ps_count = [int]$matches[8]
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

# Dumps: #0..#2 = phone closed (early), #3..#5 = phone open (late)
$earlyDumps = $recent[0..2]
$lateDumps  = $recent[3..5]

$earlyPS = @{}; $earlyVS = @{}
foreach ($s in $earlyDumps) {
    $r = Get-DumpRange $lines $s $dumpStarts
    foreach ($e in (Get-VsEntries $lines $r.start $r.end)) {
        $earlyVS[$e.vs] = $true
        foreach ($p in $e.pss) { $earlyPS[$p] = $true }
    }
}

$lateAggrPS = @{}; $lateAggrVS = @{}; $lateAllEntries = @()
foreach ($s in $lateDumps) {
    $r = Get-DumpRange $lines $s $dumpStarts
    $entries = Get-VsEntries $lines $r.start $r.end
    foreach ($e in $entries) {
        $lateAggrVS[$e.vs] = ($lateAggrVS[$e.vs] + 1)   # count of dumps it appears in
        foreach ($p in $e.pss) { $lateAggrPS[$p] = ($lateAggrPS[$p] + 1) }
    }
    $lateAllEntries += $entries
}

Write-Host "=== PS hashes present in ALL 3 late dumps but NONE of the 3 early dumps ==="
$lateAggrPS.GetEnumerator() | Where-Object { $_.Value -ge 3 -and -not $earlyPS.ContainsKey($_.Key) } | ForEach-Object {
    Write-Host ("  PS {0}  (in {1}/3 late dumps)" -f $_.Key, $_.Value)
}
Write-Host ""

Write-Host "=== VS hashes present in ALL 3 late dumps but NONE of the 3 early dumps ==="
$candidateVS = @()
$lateAggrVS.GetEnumerator() | Where-Object { $_.Value -ge 3 -and -not $earlyVS.ContainsKey($_.Key) } | ForEach-Object {
    $candidateVS += $_.Key
    Write-Host ("  VS {0}  (in {1}/3 late dumps)" -f $_.Key, $_.Value)
}
Write-Host ""

# For each candidate VS, show its details from the last dump (RTs, PSes, draw kinds).
Write-Host "=== Candidate VS details (from last dump) ==="
$lastR = Get-DumpRange $lines $recent[-1] $dumpStarts
$lastEntries = Get-VsEntries $lines $lastR.start $lastR.end
foreach ($vs in $candidateVS) {
    $e = $lastEntries | Where-Object { $_.vs -eq $vs } | Select-Object -First 1
    if ($e) {
        Write-Host ("  VS {0}  total={1}  D={2} DI={3} DInst={4} DIInst={5}" -f $e.vs, $e.total, $e.d, $e.di, $e.dinst, $e.diinst)
        foreach ($rt in $e.rts) { Write-Host "      RT $rt" }
        foreach ($ps in $e.pss) { Write-Host "      PS $ps" }
    }
}
Write-Host ""

# Independent NUI-shape filter on the last dump only
Write-Host "=== NUI-shape entries in last dump (D>0, single non-DSV BGRA/RGBA RT, total<=1200) ==="
foreach ($e in $lastEntries) {
    if ($e.d -gt 0 -and $e.total -le 1200 -and $e.rt_count -eq 1) {
        $rt = $e.rts[0]
        if ($rt -match 'BGRA8\s+numRT=1\s+DSV=0' -or $rt -match 'RGBA8\s+numRT=1\s+DSV=0') {
            Write-Host ("  VS {0}  total={1}  D={2} DI={3}" -f $e.vs, $e.total, $e.d, $e.di)
            Write-Host "      RT $rt"
            foreach ($ps in $e.pss) { Write-Host "      PS $ps" }
        }
    }
}
