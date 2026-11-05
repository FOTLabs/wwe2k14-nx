# Compiles only the app's own sources (not the generated game code) and reports errors, so app errors show in minutes
# instead of after the long generated build.
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\win\build_app_objects.ps1 [-Build out/pc] [-Jobs 4]
param([string]$Build = 'out/pc', [int]$Jobs = 4)
. (Join-Path $PSScriptRoot 'env.ps1')
Set-Location (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$objects = & ninja -C $Build -t targets all | ForEach-Object { ($_ -split ':')[0] } |
    Where-Object { $_ -match '^CMakeFiles/sa2\.dir/.*\.obj$' -and $_ -notmatch 'generated' }
Write-Host "app objects: $($objects.Count)"
$list = Join-Path $env:TEMP 'wwe2k14_app_objects.rsp'
$failed = 0
# ninja takes targets on the command line: in groups, so the line stays short.
for ($i = 0; $i -lt $objects.Count; $i += 40) {
    $group = $objects[$i..([Math]::Min($i + 39, $objects.Count - 1))]
    & ninja -C $Build -k 0 -j $Jobs @group
    if ($LASTEXITCODE -ne 0) { $failed++ }
}
Write-Host "groups with failures: $failed"
exit $failed
