# Boots the PC build for a fixed time and keeps its output, then stops it (the window starts minimised and muted).
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\win\boot_pc.ps1 -Out F:\ufc3-work\wwe2k14\boot1 [-Seconds 120] [-GameRoot <disc image or folder>] [-Extra '--flag=value']
param(
    [Parameter(Mandatory)][string]$Out,
    [int]$Seconds = 120,
    [string]$GameRoot = 'D:\WWE 2K14 (USA, Europe) (En,Fr,De,Es,It)\WWE 2K14 (USA, Europe) (En,Fr,De,Es,It).iso',
    [string]$Extra = ''
)
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
New-Item -ItemType Directory -Force $Out | Out-Null
$exe = Join-Path $root 'out\pc\sa2.exe'
$arguments = "--game_data_root=`"$GameRoot`" $Extra"
$p = Start-Process -FilePath $exe -ArgumentList $arguments -WorkingDirectory (Split-Path $exe) -PassThru `
    -RedirectStandardOutput (Join-Path $Out 'stdout.log') -RedirectStandardError (Join-Path $Out 'stderr.log')
$exited = $p.WaitForExit($Seconds * 1000)
if ($exited) {
    "exited by itself, code $($p.ExitCode)"
} else {
    "still running after $Seconds s: stopping it"
    Stop-Process -Id $p.Id -Force
}
# A crash leaves Windows' error reporter holding a dead copy of the game, which locks sa2.exe against the next link.
Get-CimInstance Win32_Process -Filter "Name='WerFault.exe'" | Where-Object { $_.CommandLine -match "-p $($p.Id)\b" } |
    ForEach-Object { "stopping the error reporter of this run"; Stop-Process -Id $_.ProcessId -Force }
Get-ChildItem (Split-Path $exe) -File | Where-Object { $_.Extension -eq '.log' -and $_.LastWriteTime -gt (Get-Date).AddSeconds(-$Seconds - 30) } |
    ForEach-Object { Copy-Item $_.FullName $Out; "kept $($_.Name)" }
# The game's own log goes to out\pc\logs and the next run replaces it.
Get-ChildItem (Join-Path (Split-Path $exe) 'logs') -File -ErrorAction SilentlyContinue | Where-Object { $_.LastWriteTime -gt (Get-Date).AddSeconds(-$Seconds - 30) } |
    ForEach-Object { Copy-Item $_.FullName $Out; "kept $($_.Name)" }
