[Console]::OutputEncoding = [System.Text.Encoding]::UTF8
$ErrorActionPreference = 'Stop'

$markerPath = Join-Path $env:LOCALAPPDATA 'FiveM\FiveM.app\plugins\mhfx_marker.txt'
$logPath    = Join-Path $env:LOCALAPPDATA 'FiveM\FiveM.app\plugins\MariusHybridFX.log'

# Each step: short label + instruction. The marker stays "active" for 5 dump
# cycles (~30s @ 95fps), so the user just needs to STAY in that state ~10s
# after we drop the file.
$steps = @(
    @{ label = 'baseline_a'    ; action = "Reste tranquille en jeu, a pied, scene calme. Aucun menu ouvert." }
    @{ label = 'phone_open'    ; action = "OUVRE le telephone. Reste avec le tel ouvert." }
    @{ label = 'phone_typing'  ; action = "Avec le tel toujours ouvert, NAVIGUE dans une app (contacts, messages...)." }
    @{ label = 'phone_close'   ; action = "FERME le telephone. Reste a pied calme." }
    @{ label = 'pause_menu'    ; action = "Appuie ECHAP pour ouvrir le menu pause GTA. Reste sur le menu." }
    @{ label = 'pause_map'     ; action = "Dans le menu pause, va sur l'onglet MAP." }
    @{ label = 'unpause'       ; action = "ECHAP pour reprendre le jeu. Reste a pied calme." }
    @{ label = 'f8_console'    ; action = "Appuie F8 pour ouvrir la console. Laisse-la ouverte." }
    @{ label = 'chat_open'     ; action = "Appuie T (ou la touche chat de ton serveur). Laisse le champ chat ouvert." }
    @{ label = 'chat_close'    ; action = "Ferme le chat (ECHAP). Reste a pied calme." }
    @{ label = 'in_vehicle'    ; action = "Monte dans une voiture. Reste a l'arret, moteur tournant." }
    @{ label = 'driving'       ; action = "Conduis pendant ~10 secondes. Vitesse normale." }
    @{ label = 'baseline_b'    ; action = "Sors de la voiture, marche tranquille. Etat final calme." }
)

Write-Host ''
Write-Host '===========================================================================' -ForegroundColor Cyan
Write-Host '  MariusHybridFX - Interactive Marker Runner' -ForegroundColor Cyan
Write-Host '===========================================================================' -ForegroundColor Cyan
Write-Host ''
Write-Host "Marker file : $markerPath" -ForegroundColor DarkGray
Write-Host "Log file    : $logPath"    -ForegroundColor DarkGray
Write-Host ''
Write-Host "Pour chaque etape :"
Write-Host "  1. Tu mets FiveM dans l'etat decrit"
Write-Host "  2. Tu reviens ici et tu appuies [ENTER]"
Write-Host "  3. Le marker est pose, je t'affiche un compte-a-rebours de 10s"
Write-Host "  4. Pendant ces 10s tu RESTES dans cet etat"
Write-Host "  5. Etape suivante"
Write-Host ''
Read-Host 'Pret ? Appuie [ENTER] pour commencer'

$startTime = Get-Date

for ($i = 0; $i -lt $steps.Count; $i++) {
    $step = $steps[$i]
    $n    = $i + 1
    $tot  = $steps.Count

    Write-Host ''
    Write-Host ('-------  Etape {0}/{1} : {2}  -------' -f $n, $tot, $step.label) -ForegroundColor Yellow
    Write-Host ('  -> ' + $step.action) -ForegroundColor White
    Write-Host ''
    Read-Host '  Appuie [ENTER] quand tu y es'

    # Drop the marker file. The plugin polls once per ~60 frames (~0.6s).
    Set-Content -Path $markerPath -Value $step.label -Encoding ASCII -Force

    # Hold the state ~10s = 1 dump tagged + buffer.
    for ($t = 10; $t -gt 0; $t--) {
        Write-Host ('    holding "{0}" ... {1}s ' -f $step.label, $t) -ForegroundColor DarkGray -NoNewline
        Write-Host "`r" -NoNewline
        Start-Sleep -Seconds 1
    }
    Write-Host ('    holding "{0}" ... DONE   ' -f $step.label) -ForegroundColor Green
}

$elapsed = (Get-Date) - $startTime
Write-Host ''
Write-Host '===========================================================================' -ForegroundColor Green
Write-Host ('  TERMINE - {0} etapes en {1:mm\:ss}' -f $steps.Count, $elapsed) -ForegroundColor Green
Write-Host '===========================================================================' -ForegroundColor Green
Write-Host ''
Write-Host '  -> Tu peux maintenant lancer l''analyse :' -ForegroundColor Cyan
Write-Host '    powershell -File C:\Users\Marius\Dev\MariusHybridFX\analyze_markers.ps1' -ForegroundColor White
Write-Host ''
