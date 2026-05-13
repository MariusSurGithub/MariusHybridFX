param(
    [string]$LogPath = (Join-Path $env:LOCALAPPDATA 'FiveM\FiveM.app\plugins\MariusHybridFX.log')
)
[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$ErrorActionPreference = 'Stop'

$fs = [System.IO.File]::Open($LogPath, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite)
$sr = New-Object System.IO.StreamReader($fs)
$content = $sr.ReadToEnd()
$sr.Close(); $fs.Close()
$lines = $content -split "`n"

# Parse blocks. Marker label is captured from the [MARK=foo] tag in the dump
# header; un-tagged dumps are bucketed under '_untagged'.
$blocks   = New-Object System.Collections.Generic.List[Object]
$cur      = $null
$curEntry = $null
foreach ($ln in $lines) {
    if ($ln -match '^\[(\d\d):(\d\d):(\d\d)\.\d+\] \[info \] \[tid=\s*\d+\] frame draw stats(?: \[MARK=([^\]]+)\])?: total=(\d+) uniqueVS=(\d+)') {
        if ($cur) { $blocks.Add($cur) | Out-Null }
        $label = if ($matches[4]) { $matches[4] } else { '_untagged' }
        $cur = [PSCustomObject]@{
            ts      = ('{0}:{1}:{2}' -f $matches[1], $matches[2], $matches[3])
            label   = $label
            total   = [int]$matches[5]
            uniq    = [int]$matches[6]
            entries = New-Object System.Collections.Generic.List[Object]
        }
        $curEntry = $null
    }
    elseif ($cur -and $ln -match '^\[\d\d:\d\d:\d\d\.\d+\] \[info \] \[tid=\s*\d+\]\s+#\d+\s+([0-9a-f]{16})\s+total=(\d+)\s+D=(\d+)\s+DI=(\d+)\s+DInst=(\d+)\s+DIInst=(\d+)\s+RT=(\d+)\s+PS=(\d+)') {
        $curEntry = [PSCustomObject]@{
            hash      = $matches[1]
            total     = [int]$matches[2]
            D         = [int]$matches[3]
            DI        = [int]$matches[4]
            DInst     = [int]$matches[5]
            DIInst    = [int]$matches[6]
            rts       = New-Object System.Collections.Generic.List[string]
            ps_hashes = New-Object System.Collections.Generic.List[string]
        }
        $cur.entries.Add($curEntry) | Out-Null
    }
    elseif ($curEntry -and $ln -match '^\[\d\d:\d\d:\d\d\.\d+\] \[info \] \[tid=\s*\d+\]\s+RT (\d+)x(\d+)\s+(\S+)\s+numRT=(\d+) DSV=(\d+)') {
        $curEntry.rts.Add(('{0}x{1} {2} N={3} D={4}' -f $matches[1], $matches[2], $matches[3], $matches[4], $matches[5])) | Out-Null
    }
    elseif ($curEntry -and $ln -match '^\[\d\d:\d\d:\d\d\.\d+\] \[info \] \[tid=\s*\d+\]\s+RT (\d+)x(\d+) fmt=(\d+)\s+numRT=(\d+) DSV=(\d+)') {
        $curEntry.rts.Add(('{0}x{1} fmt{2} N={3} D={4}' -f $matches[1], $matches[2], $matches[3], $matches[4], $matches[5])) | Out-Null
    }
    elseif ($curEntry -and $ln -match '^\[\d\d:\d\d:\d\d\.\d+\] \[info \] \[tid=\s*\d+\]\s+PS ([0-9a-f]{16})') {
        $curEntry.ps_hashes.Add($matches[1]) | Out-Null
    }
}
if ($cur) { $blocks.Add($cur) | Out-Null }

Write-Host ("Total dump blocks parsed: {0}" -f $blocks.Count)

# Group blocks by marker label.
$byLabel = @{}
foreach ($b in $blocks) {
    if (-not $byLabel.ContainsKey($b.label)) { $byLabel[$b.label] = New-Object System.Collections.Generic.List[Object] }
    $byLabel[$b.label].Add($b) | Out-Null
}

Write-Host ''
Write-Host '=== Blocks per marker label ==='
foreach ($k in ($byLabel.Keys | Sort-Object)) {
    Write-Host ("  {0,-18} : {1} block(s)" -f $k, $byLabel[$k].Count)
}

# Build per-label aggregation: hash -> { total, D, DI, n, rts, ps }
function AggregateLabel($label) {
    $result = @{}
    if (-not $byLabel.ContainsKey($label)) { return $result }
    foreach ($b in $byLabel[$label]) {
        foreach ($e in $b.entries) {
            if (-not $result.ContainsKey($e.hash)) {
                $result[$e.hash] = [PSCustomObject]@{
                    total = 0; D = 0; DI = 0; n = 0
                    rts = New-Object System.Collections.Generic.HashSet[string]
                    ps  = New-Object System.Collections.Generic.HashSet[string]
                }
            }
            $r = $result[$e.hash]
            $r.total += $e.total
            $r.D     += $e.D
            $r.DI    += $e.DI
            $r.n     += 1
            foreach ($rs in $e.rts)       { [void]$r.rts.Add($rs) }
            foreach ($ph in $e.ps_hashes) { [void]$r.ps.Add($ph) }
        }
    }
    return $result
}

$agg = @{}
foreach ($k in $byLabel.Keys) { $agg[$k] = AggregateLabel $k }

# Diff: hashes EXCLUSIVE to $target, absent from $excludeLabels list.
function PrintExclusive($target, $excludeLabels, [int]$minDraws = 1) {
    if (-not $agg.ContainsKey($target)) {
        Write-Host ("  (no data for label '{0}')" -f $target) -ForegroundColor DarkGray
        return
    }
    $tgt = $agg[$target]
    Write-Host ''
    Write-Host ("=== EXCLUSIVE to '{0}'  (absent from {1})  minDraws={2} ===" -f $target, ($excludeLabels -join ','), $minDraws) -ForegroundColor Yellow
    $found = 0
    foreach ($h in ($tgt.Keys | Sort-Object)) {
        $excluded = $false
        foreach ($x in $excludeLabels) {
            if ($agg.ContainsKey($x) -and $agg[$x].ContainsKey($h)) { $excluded = $true; break }
        }
        if ($excluded) { continue }
        $a = $tgt[$h]
        $avgD  = [math]::Round($a.D  / [math]::Max($a.n,1))
        $avgDI = [math]::Round($a.DI / [math]::Max($a.n,1))
        if (($avgD + $avgDI) -lt $minDraws) { continue }

        $found++
        $rt = if ($a.rts.Count -gt 0) { ($a.rts | Select-Object -First 4) -join ' | ' } else { '(no RT)' }
        $ps = if ($a.ps.Count  -gt 0) { ($a.ps  | Select-Object -First 3) -join ' | ' } else { '(no PS)' }
        # Highlight ptr-fallback hashes (bit 63 = high nibble starts with 8..f).
        $isPtr = ($h.Substring(0,1) -match '[89a-f]')
        $tag   = if ($isPtr) { '[PTR]' } else { '     ' }
        Write-Host ('  {0} {1}  D={2,4} DI={3,4}' -f $tag, $h, $avgD, $avgDI)
        Write-Host ('         RT: {0}' -f $rt) -ForegroundColor DarkGray
        Write-Host ('         PS: {0}' -f $ps) -ForegroundColor DarkGray
    }
    if ($found -eq 0) { Write-Host '  (none)' -ForegroundColor DarkGray }
}

# Use only the explicit calm baselines. '_untagged' was 10+ min of normal
# gameplay before the marker protocol began -- way too broad to filter on.
$baselines = @('baseline_a','baseline_b')

PrintExclusive 'phone_open'   ($baselines + @('phone_close'))             3
PrintExclusive 'phone_typing' ($baselines + @('phone_close'))             3
PrintExclusive 'pause_menu'   ($baselines + @('unpause'))                 3
PrintExclusive 'pause_map'    ($baselines + @('unpause'))                 3
PrintExclusive 'f8_console'   ($baselines + @('chat_close'))              3
PrintExclusive 'chat_open'    ($baselines + @('chat_close'))              3
PrintExclusive 'in_vehicle'   ($baselines)                                3
PrintExclusive 'driving'      ($baselines + @('in_vehicle'))              3

Write-Host ''
Write-Host '=== ALL-states D-only persistent (post-FX OR always-on UI) ===' -ForegroundColor Cyan
if ($agg.ContainsKey('baseline_a')) {
    $persistent = @()
    foreach ($h in $agg['baseline_a'].Keys) {
        $a = $agg['baseline_a'][$h]
        if ($a.D -gt 0 -and $a.DI -eq 0) {
            $persistent += [PSCustomObject]@{ hash = $h; D = $a.D; n = $a.n; rts = $a.rts; ps = $a.ps }
        }
    }
    $persistent | Sort-Object -Property D -Descending | Select-Object -First 20 | ForEach-Object {
        $avg = [math]::Round($_.D / [math]::Max($_.n,1))
        $rt = if ($_.rts.Count -gt 0) { ($_.rts | Select-Object -First 4) -join ' | ' } else { '(no RT)' }
        $ps = if ($_.ps.Count  -gt 0) { ($_.ps  | Select-Object -First 3) -join ' | ' } else { '(no PS)' }
        $isPtr = ($_.hash.Substring(0,1) -match '[89a-f]')
        $tag   = if ($isPtr) { '[PTR]' } else { '     ' }
        Write-Host ('  {0} {1}  D-only={2,4}' -f $tag, $_.hash, $avg)
        Write-Host ('         RT: {0}' -f $rt) -ForegroundColor DarkGray
        Write-Host ('         PS: {0}' -f $ps) -ForegroundColor DarkGray
    }
}

Write-Host ''
Write-Host 'Done.' -ForegroundColor Green
