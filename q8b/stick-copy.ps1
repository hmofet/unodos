# q8b/stick-copy.ps1 - runs on the board's Windows; started by deploy.sh.
$ErrorActionPreference = 'Stop'
$h = $env:USERPROFILE
$v = @(Get-Volume | Where-Object { $_.FileSystemLabel -eq 'UNODOS' -and $_.DriveType -eq 'Removable' -and $_.DriveLetter })
if ($v.Count -ne 1) { throw "expected one removable UNODOS volume, found $($v.Count)" }
$d = "$($v[0].DriveLetter):"
tar -xf "$h\unodos-esp.tar" -C "$d\"
if ($LASTEXITCODE) { throw 'tar failed' }
Copy-Item "$h\unodos-urc.cfg" "$d\URC.CFG" -Force
Write-VolumeCache $v[0].DriveLetter
$n = 0
foreach ($l in Get-Content "$h\unodos-esp.sha256") {
    if ($l -notmatch '^([0-9a-f]{64})\s+\*?\./(.+)$') { continue }
    $want = $Matches[1]; $f = "$d\" + $Matches[2].Replace('/', '\')
    if ((Get-FileHash $f -Algorithm SHA256).Hash -ne $want) { throw "hash mismatch: $f" }
    $n++
}
Remove-Item "$h\unodos-esp.tar", "$h\unodos-esp.sha256", "$h\unodos-urc.cfg", "$h\unodos-stick-copy.ps1"
"OK: $n files verified on $d"
