param(
    [string]$LogPath = 'C:\Users\Marius\AppData\Local\FiveM\FiveM.app\plugins\MariusHybridFX.log'
)
$ErrorActionPreference = 'Stop'

function ToSec($h, $m, $s) { return [int]$h * 3600 + [int]$m * 60 + [int]$s }

# State windows from this run.
$states = @(
    @{ name = '1.baseline';    start = (ToSec 21 01 01); end = (ToSec 21 01 13) },
    @{ name = '2.phone_open';  start = (ToSec 21 01 16); end = (ToSec 21 01 28) },
    @{ name = '3.phone_close'; start = (ToSec 21 01 31); end = (ToSec 21 01 43) },
    @{ name = '4.pause_menu';  start = (ToSec 21 01 46); end = (ToSec 21 01 58) },
    @{ name = '5.baseline2';   start = (ToSec 21 02 01); end = (ToSec 21 02 13) },
    @{ name = '6.f8_console';  start = (ToSec 21 02 16); end = (ToSec 21 02 30) }
)

$fs = [System.IO.File]::Open($LogPath, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
$sr = New-Object System.IO.StreamReader($fs)
$content = $sr.ReadToEnd()
$sr.Close(); $fs.Close()
$lines = $content -split "`n"

# Parse blocks: each "frame draw stats" header opens a block; subsequent #N lines
# and "      RT WxH ..." lines belong to the most recent #N entry.
$blocks  = New-Object System.Collections.Generic.List[Object]
$cur     = $null
$curEntry = $null
foreach ($ln in $lines) {
    if ($ln -match '^\[(\d\d):(\d\d):(\d\d)\.\d+\] \[info \] \[tid=\s*\d+\] frame draw stats: total=(\d+) uniqueVS=(\d+)') {
        if ($cur) { $blocks.Add($cur) | Out-Null }
        $sec = ToSec $matches[1] $matches[2] $matches[3]
        $cur = [PSCustomObject]@{
            sec = $sec; ts = ('{0}:{1}:{2}' -f $matches[1], $matches[2], $matches[3])
            total = [int]$matches[4]; uniq = [int]$matches[5]
            entries = New-Object System.Collections.Generic.List[Object]
        }
        $curEntry = $null
    }
    elseif ($cur -and $ln -match '^\[\d\d:\d\d:\d\d\.\d+\] \[info \] \[tid=\s*\d+\]\s+#\d+\s+([0-9a-f]{16})\s+total=(\d+)\s+D=(\d+)\s+DI=(\d+)\s+DInst=(\d+)\s+DIInst=(\d+)(?:\s+RT=(\d+))?') {
        $curEntry = [PSCustomObject]@{
            hash = $matches[1]; total = [int]$matches[2]
            D = [int]$matches[3]; DI = [int]$matches[4]
            DInst = [int]$matches[5]; DIInst = [int]$matches[6]
            rts = New-Object System.Collections.Generic.List[string]
        }
        $cur.entries.Add($curEntry) | Out-Null
    }
    elseif ($curEntry -and $ln -match '^\[\d\d:\d\d:\d\d\.\d+\] \[info \] \[tid=\s*\d+\]\s+RT (\d+)x(\d+)\s+(\S+)\s+numRT=(\d+) DSV=(\d+)') {
        # New RT line with named format.
        $curEntry.rts.Add(('{0}x{1} {2} N={3} D={4}' -f $matches[1], $matches[2], $matches[3], $matches[4], $matches[5])) | Out-Null
    }
    elseif ($curEntry -and $ln -match '^\[\d\d:\d\d:\d\d\.\d+\] \[info \] \[tid=\s*\d+\]\s+RT (\d+)x(\d+) fmt=(\d+)\s+numRT=(\d+) DSV=(\d+)') {
        # New RT line with numeric fmt fallback.
        $curEntry.rts.Add(('{0}x{1} fmt{2} N={3} D={4}' -f $matches[1], $matches[2], $matches[3], $matches[4], $matches[5])) | Out-Null
    }
}
if ($cur) { $blocks.Add($cur) | Out-Null }
Write-Host ("Total blocks parsed: {0}" -f $blocks.Count)

# Aggregate per state: hash -> {avgTotal, D, DI, rts (set)}
$stateData = @{}
foreach ($st in $states) {
    $matched = @($blocks | Where-Object { $_.sec -ge $st.start -and $_.sec -le $st.end })
    Write-Host ("{0,-16} : {1} block(s) [{2}-{3}]" -f $st.name, $matched.Count, $st.start, $st.end)
    $hashAgg = @{}
    foreach ($b in $matched) {
        foreach ($e in $b.entries) {
            if (-not $hashAgg.ContainsKey($e.hash)) {
                $hashAgg[$e.hash] = [PSCustomObject]@{
                    total = 0; D = 0; DI = 0; n = 0
                    rts = New-Object System.Collections.Generic.HashSet[string]
                }
            }
            $hashAgg[$e.hash].total += $e.total
            $hashAgg[$e.hash].D     += $e.D
            $hashAgg[$e.hash].DI    += $e.DI
            $hashAgg[$e.hash].n     += 1
            foreach ($r in $e.rts) { [void]$hashAgg[$e.hash].rts.Add($r) }
        }
    }
    $stateData[$st.name] = $hashAgg
}

# Print analysis subsets.
function FormatLine($name, $h, $a) {
    $rt = if ($a.rts.Count -gt 0) { ($a.rts | Select-Object -First 3) -join ' | ' } else { '(none)' }
    return ('  {0,-9}  D={1,4}  DI={2,4}  RT={3}' -f $name, [math]::Round($a.D/[math]::Max($a.n,1)), [math]::Round($a.DI/[math]::Max($a.n,1)), $rt)
}

# For each state, find hashes that ONLY appear there.
function PrintExclusive($targetState, $excludeStates) {
    Write-Host ''
    Write-Host ('=== EXCLUSIVE to {0} (absent from {1}) ===' -f $targetState, ($excludeStates -join ','))
    $tgtMap = $stateData[$targetState]
    foreach ($h in ($tgtMap.Keys | Sort-Object)) {
        $excluded = $false
        foreach ($x in $excludeStates) {
            if ($stateData[$x].ContainsKey($h)) { $excluded = $true; break }
        }
        if (-not $excluded) {
            $a = $tgtMap[$h]
            $rt = if ($a.rts.Count -gt 0) { ($a.rts | Select-Object -First 4) -join ' | ' } else { '(no RT)' }
            $tot = [math]::Round($a.total / [math]::Max($a.n,1))
            $d   = [math]::Round($a.D     / [math]::Max($a.n,1))
            $di  = [math]::Round($a.DI    / [math]::Max($a.n,1))
            Write-Host ('  {0}  total={1,4} D={2,4} DI={3,4}' -f $h, $tot, $d, $di)
            Write-Host ('     RT: {0}' -f $rt)
        }
    }
}

PrintExclusive '2.phone_open'  @('1.baseline', '3.phone_close', '5.baseline2')
PrintExclusive '4.pause_menu'  @('1.baseline', '5.baseline2')
PrintExclusive '6.f8_console'  @('1.baseline', '5.baseline2')

# Persistent D-only candidates (post-FX or always-on UI)
Write-Host ''
Write-Host '=== ALL-states D-only persistent (post-FX OR always-on NUI) ==='
$allHashes = New-Object System.Collections.Generic.HashSet[string]
foreach ($k in $stateData.Keys) { foreach ($h in $stateData[$k].Keys) { [void]$allHashes.Add($h) } }
$persistent = @()
foreach ($h in $allHashes) {
    $inAll = $true
    foreach ($s in $stateData.Keys) {
        if (-not $stateData[$s].ContainsKey($h)) { $inAll = $false; break }
    }
    if ($inAll) {
        $a5 = $stateData['5.baseline2'][$h]
        $isDOnly = ($a5.D -gt 0 -and $a5.DI -eq 0)
        if ($isDOnly) {
            $persistent += [PSCustomObject]@{ hash = $h; D = $a5.D; rts = $a5.rts }
        }
    }
}
$persistent | Sort-Object -Property D -Descending | ForEach-Object {
    $rt = if ($_.rts.Count -gt 0) { ($_.rts | Select-Object -First 4) -join ' | ' } else { '(no RT)' }
    Write-Host ('  {0}  D-only={1,4}' -f $_.hash, $_.D)
    Write-Host ('     RT: {0}' -f $rt)
}

# Top heaviest hashes in baseline2 with their RT classification
Write-Host ''
Write-Host '=== TOP 10 hashes in baseline2 with RT classification ==='
$top = $stateData['5.baseline2'].GetEnumerator() | Sort-Object -Property { [int]$_.Value.total } -Descending | Select-Object -First 10
foreach ($kv in $top) {
    $h = $kv.Key; $a = $kv.Value
    $tot = [math]::Round($a.total / [math]::Max($a.n,1))
    $d   = [math]::Round($a.D     / [math]::Max($a.n,1))
    $di  = [math]::Round($a.DI    / [math]::Max($a.n,1))
    $rt = if ($a.rts.Count -gt 0) { ($a.rts | Select-Object -First 5) -join ' | ' } else { '(no RT)' }
    Write-Host ('  {0}  total={1,4} D={2,4} DI={3,4}' -f $h, $tot, $d, $di)
    Write-Host ('     RT: {0}' -f $rt)
}

Write-Host ''
Write-Host 'Done.'
