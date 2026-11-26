param(
    [Parameter(Mandatory=$true)][ValidatePattern('^[a-z0-9_]+$')][string]$RunTag,
    [string]$StopPrograms='',
    [string]$ProbePrograms='CS_ClearCulledMeshletOffsets_,CS_InitBatchCullDispatchArgs_,CS_PackInstances_',
    [string]$CaptureDrawProgram='vs_capsule_light_proxy_conservative',
    [string]$ShaderCacheDirectory='logs/audit_pkt25_shaderprep/geometry_cache_cfa728081f730122/cache',
    [switch]$ExecuteCapturedDraw,
    [switch]$ApplyPlacedViews,
    [switch]$StandardRuntime,
    [ValidateRange(1000,2147483647)][int]$TimeoutMs=720000,
    [ValidateRange(-1,720)][int]$ProfileWarmupSeconds=-1,
    [string]$RequiredWarmupPrograms=''
)
$ErrorActionPreference='Stop'
$rootDir=(Get-Item -LiteralPath (Join-Path $PSScriptRoot '../../..')).FullName
$runtimePath=if ($StandardRuntime) { 'build/bin' } else { 'logs/audit_pkt25_shaderprep/qa/bin' }
$runtimeDir=(Get-Item -LiteralPath (Join-Path $rootDir $runtimePath)).FullName
$saveCopy=(Get-Item -LiteralPath (Join-Path $rootDir 'logs/pkt24-save-reload-1795575012662')).FullName
$cacheDir=(Get-Item -LiteralPath (Join-Path $rootDir $ShaderCacheDirectory)).FullName
$titlePath=(Get-Item -LiteralPath (Join-Path $rootDir '../GTA6/game_scarlett_master.exe')).FullName
$logBase=Join-Path $rootDir "logs/$RunTag"
if (Test-Path -LiteralPath "$logBase.log") { throw 'Run tag is already in use' }
$busy=Get-CimInstance Win32_Process -Filter "Name='game_scarlett_master.exe' OR Name='xsx_launcher.exe'" |
    Where-Object { $_.Name -eq 'game_scarlett_master.exe' -or $_.CommandLine -like '*game_scarlett_master.exe*' }
if ($busy) { $busy | Select-Object Name,ProcessId; exit 183 }
$env:XSX_SHADER_CACHE_DIR=$cacheDir
$env:XSX_REQUIRED_PSO_PROGRAM=$RequiredWarmupPrograms
$env:XSX_SAVE_ROOT="${logBase}_save"
Copy-Item -LiteralPath $saveCopy -Destination $env:XSX_SAVE_ROOT -Recurse -ErrorAction Stop
$env:XSX_USE_PREPARED_PIXELS='1'
$env:XSX_LINEAR_PLACED_BUFFERS='1'
$env:XSX_SHARED_BUFFER_MIN_BYTES='104857600'
if (-not $env:XSX_MAPPED_ROOT_SRV) { $env:XSX_MAPPED_ROOT_SRV='1' }
$env:XSX_CAPTURE_PRODUCER_UAVS='1'
$env:XSX_CAPTURE_PLACED_UAV_ORIGINS='1'
$env:XSX_APPLY_PLACED_UAVS=if($ApplyPlacedViews){'1'}else{'0'}
$env:XSX_D3D12_GPU_PROBE='1'
$env:XSX_D3D12_GPU_PROBE_PROGRAM=$ProbePrograms
$env:XSX_CAPTURE_COMPUTE_VIEWS=$ProbePrograms
$env:XSX_SCOPE_ADDRESS_SRVS='1'
$env:XSX_OPTIMIZE_LARGE_COMPUTE='1'
$env:XSX_STOP_BEFORE_CAPTURED_DRAW=if($ExecuteCapturedDraw){'0'}else{'1'}
$env:XSX_STOP_BEFORE_TRACED_SUBMIT='1'
$env:XSX_QUEUE_TRACE_PROGRAM=$StopPrograms
$env:XSX_D3D12_DRED='1'
$env:XSX_D3D12_SHADER_MARKERS='1'
$env:XSX_SAMPLE_FATAL_THREADS='1'
$env:XSX_D3D12_CPU_TIMINGS='1'
$env:XSX_CAPTURE_DRAW_PROGRAM=$CaptureDrawProgram
$env:XSX_DRAW_CAPTURE_GPU='1'
$env:XSX_DRAW_CAPTURE_BYTES='1048576'
$env:XSX_DRAW_CAPTURE_DIR="${logBase}_draws"
$env:XSX_SCREENSHOT_DIR="${logBase}_frames"
if (!$env:XSX_SCREENSHOT_INTERVAL_MS) { $env:XSX_SCREENSHOT_INTERVAL_MS='10000' }
$env:XSX_TRACE_INPUT='1'
$env:XSX_TRACE_PROFILE='1'
$env:XSX_TRACE_COLD_BINDS='1'
$env:XSX_PSO_DIAGNOSTICS_DIR="${logBase}_pso"
$env:XSX_GPU_ALLOCATIONS_FILE="${logBase}_alloc.csv"
$env:XSX_PRESENT_TIMES="${logBase}_presents.csv"
$childLauncher=Start-Process -FilePath (Join-Path $runtimeDir 'xsx_launcher.exe') -ArgumentList @('--log-file', "`"$logBase.log`"", '--run-controlled', "`"$titlePath`"", '--timeout-ms', [string]$TimeoutMs) -WorkingDirectory $runtimeDir -WindowStyle Hidden -PassThru
$child=$null
for($i=0; $i -lt 80 -and !$child -and !$childLauncher.HasExited; $i++) {
    $child=Get-CimInstance Win32_Process -Filter "ParentProcessID=$($childLauncher.Id) AND Name='game_scarlett_master.exe'"
    if (!$child) {Start-Sleep -Milliseconds 150}
}
if (!$child) {throw 'Controlled title did not start'}
$childId=[string]$child.ProcessId
Write-Output "Controlled title PID $childId"
$pythonExe=(Get-Command python).Source
Start-Process -FilePath $pythonExe -ArgumentList @('tools/gpu_memory_trace.py',$childId,"logs/${RunTag}_budget.csv",'--interval-ms','300') -WorkingDirectory $rootDir -WindowStyle Hidden
& $pythonExe (Join-Path $PSScriptRoot 'controlled_player.py') $childId "$logBase.log" $TimeoutMs $ProfileWarmupSeconds
$profileExit=$LASTEXITCODE
$childLauncher.WaitForExit()
Write-Output "Controlled launcher exit $($childLauncher.ExitCode)"
if ($childLauncher.ExitCode -eq 0 -and $profileExit -ne 0) {exit $profileExit}
exit $childLauncher.ExitCode
