# q8b/wipe-stick.ps1 - turn ONE named USB disk into an UnoDOS boot volume.
#
# Runs elevated on the machine the stick is plugged into. It ERASES the disk, so
# it identifies it four ways (bus, model, serial, size) and refuses on any doubt.
# Layout: GPT, one 31 GB FAT32 "UNODOS" basic-data partition. Basic data rather
# than an ESP type because UEFI boots \EFI\BOOT from any FAT volume on removable
# media, and Windows gives this type a drive letter, so a build can be copied on
# over SSH. Windows will not format FAT32 past 32 GB; the rest stays unallocated.
param(
    [Parameter(Mandatory)][string]$Serial,
    [string]$Model = 'SanDisk ExtremePro',
    [long]$Size = 128035676160,
    [string]$Letter = 'D'
)
$ErrorActionPreference = 'Stop'
$d = @(Get-Disk | Where-Object { "$($_.SerialNumber)".Trim() -eq $Serial })
if ($d.Count -ne 1) { throw "expected exactly one disk with serial $Serial, found $($d.Count)" }
$d = $d[0]
if ($d.BusType -ne 'USB')               { throw "not USB: $($d.BusType)" }
if ("$($d.FriendlyName)".Trim() -ne $Model) { throw "model is '$($d.FriendlyName)'" }
if ($d.Size -ne $Size)                  { throw "size is $($d.Size)" }
if ($d.IsBoot -or $d.IsSystem)          { throw 'that is the boot/system disk' }
"erasing disk $($d.Number): $($d.FriendlyName) $($d.SerialNumber) $($d.Size)"
Clear-Disk -Number $d.Number -RemoveData -RemoveOEM -Confirm:$false
if ((Get-Disk -Number $d.Number).PartitionStyle -eq 'RAW') { Initialize-Disk -Number $d.Number -PartitionStyle GPT }
$p = New-Partition -DiskNumber $d.Number -Size 31GB -DriveLetter $Letter
Format-Volume -Partition $p -FileSystem FAT32 -NewFileSystemLabel UNODOS -Confirm:$false | Out-Null
Get-Partition -DiskNumber $d.Number | Format-Table PartitionNumber, DriveLetter, Size, Type | Out-String
Get-Volume -DriveLetter $Letter | Format-List FileSystemLabel, FileSystem, Size, SizeRemaining | Out-String
