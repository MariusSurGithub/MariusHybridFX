$log = "$env:LOCALAPPDATA\FiveM\FiveM.app\plugins\MariusHybridFX.log"
$fs = [IO.File]::Open($log,'Open','Read','ReadWrite')
$sr = [IO.StreamReader]::new($fs)
$content = $sr.ReadToEnd()
$sr.Close(); $fs.Close()
$lines = $content -split "`n"
$hash = 'd3c455cfe6f7ac8c'
for ($i = 0; $i -lt $lines.Count; $i++) {
    if ($lines[$i] -match $hash) {
        $start = [Math]::Max(0, $i - 2)
        $end   = [Math]::Min($lines.Count - 1, $i + 15)
        for ($j = $start; $j -le $end; $j++) {
            Write-Host $lines[$j]
        }
        Write-Host "----"
    }
}
