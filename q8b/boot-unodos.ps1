# q8b/boot-unodos.ps1 - boot UnoDOS from the USB stick, once, from Windows.
#
# The Q8B boots its internal disk first and does not fall back to the stick, so
# UnoDOS needs a firmware boot entry. The first run adds one called "UnoDOS"
# (bcdedit copies {bootmgr} and repoints it), LAST in the order: Windows stays
# the default. Every run then selects it as BootNext, which the firmware uses for
# one boot only, and -Reboot restarts. Run elevated. -Remove deletes the entry.
# The way back is UnoDOS's own: URC `bootto windows` / `bootto linux`.
param([switch]$Reboot, [switch]$Remove, [string]$Label = 'UNODOS')
$ErrorActionPreference = 'Stop'

function Find-Entry {
    $id = $null
    foreach ($line in (bcdedit /enum firmware)) {
        if ($line -match '^identifier\s+(\{[0-9a-f-]{36}\})') { $id = $Matches[1] }
        elseif ($line -match '^\S+\s+\{bootmgr\}$') { $id = $null }
        elseif ($line -match '^description\s+UnoDOS\s*$' -and $id) { return $id }
    }
}
$g = Find-Entry
if ($Remove) {
    if ($g) { cmd /c "bcdedit /delete $g >nul"; if ($LASTEXITCODE) { throw 'bcdedit /delete' }; "removed $g" } else { 'no UnoDOS entry' }
    return
}
$v = @(Get-Volume | Where-Object { $_.FileSystemLabel -eq $Label -and $_.DriveLetter })
if ($v.Count -ne 1) { throw "expected one volume labelled $Label, found $($v.Count)" }
$drv = "$($v[0].DriveLetter):"
if (-not (Test-Path "$drv\EFI\BOOT\BOOTAA64.EFI")) { throw "$drv has no \EFI\BOOT\BOOTAA64.EFI" }
if (-not $g) {
    $out = (bcdedit /copy '{bootmgr}' /d 'UnoDOS') -join ' '
    if ($out -notmatch '(\{[0-9a-f-]{36}\})') { throw "bcdedit /copy: $out" }
    $g = $Matches[1]
}
# Re-point it every time: the partition GUID changes if the stick is re-made.
cmd /c "bcdedit /set $g device partition=$drv >nul";                 if ($LASTEXITCODE) { throw 'bcdedit device' }
cmd /c "bcdedit /set $g path \EFI\BOOT\BOOTAA64.EFI >nul";           if ($LASTEXITCODE) { throw 'bcdedit path' }
cmd /c "bcdedit /set {fwbootmgr} displayorder $g /addlast >nul";     if ($LASTEXITCODE) { throw 'bcdedit displayorder' }
cmd /c "bcdedit /set {fwbootmgr} bootsequence $g >nul";              if ($LASTEXITCODE) { throw 'bcdedit bootsequence' }
bcdedit /enum '{fwbootmgr}'
"UnoDOS entry $g on $drv is selected for the next boot only."
if ($Reboot) { shutdown /r /t 2 /c 'Rebooting into UnoDOS' }
