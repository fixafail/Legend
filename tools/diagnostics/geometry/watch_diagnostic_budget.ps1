param([Parameter(Mandatory)][string]$RunTag, [Parameter(Mandatory)][int]$LimitMiB,
      [ValidateRange(1, 2147483)][int]$DurationSeconds=300)
$ErrorActionPreference='Stop'
$project=(Resolve-Path (Join-Path $PSScriptRoot '../../..')).Path
$csv=Join-Path $project "logs/${RunTag}_budget.csv"
$log=Join-Path $project "logs/${RunTag}.log"
$title=(Get-Item (Join-Path $project '../GTA6/game_scarlett_master.exe')).FullName
$until=(Get-Date).AddSeconds($DurationSeconds)
while ((Get-Date) -lt $until) {
    if (Test-Path -LiteralPath $csv) {
        $rows=Get-Content -LiteralPath $csv -Tail 12 -ErrorAction SilentlyContinue
        foreach ($line in $rows) {
            $v=$line -split ','
            if ($v.Length -ne 8 -or $v[2] -notmatch '^\d+$' -or $v[4] -notmatch '^\d+$' -or $v[5] -notmatch '^\d+$') {continue}
            if ([long]$v[5] -le 0 -or [long]$v[4]-[long]$v[5] -le [long]$LimitMiB*1MB) {continue}
            $child=Get-CimInstance Win32_Process -Filter "ProcessId=$($v[2])"
            if (!$child -or $child.ExecutablePath -ne $title) {return}
            $launcher=Get-CimInstance Win32_Process -Filter "ProcessId=$($child.ParentProcessId)"
            if ($launcher.Name -ne 'xsx_launcher.exe' -or !$launcher.CommandLine.Contains($RunTag)) {return}
            "Closed controlled PID $($child.ProcessId) at $($v[0]), dedicated usage $($v[4]), budget $($v[5])" |
                Set-Content -LiteralPath (Join-Path $project "logs/${RunTag}_budget_stop.txt")
            Stop-Process -Id $child.ProcessId
            return
        }
    }
    if ((Test-Path -LiteralPath $log) -and (Get-Content -LiteralPath $log -Tail 2) -match 'Controlled process finished') {return}
    Start-Sleep -Milliseconds 150
}
