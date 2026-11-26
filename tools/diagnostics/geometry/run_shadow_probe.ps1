param(
    [string]$Suffix = 'shadowgpu',
    [ValidateRange(60000, 2147483647)][int]$TimeoutMs = 960000
)
# Visible diagnostic run of the paraboloid shadow pass. The title starts on the desktop of this
# PowerShell session; the script refuses to run unless that desktop receives the user's input.
$ErrorActionPreference = 'Stop'
Add-Type -Namespace XsxDesk -Name Native -MemberDefinition @'
[DllImport("user32.dll", SetLastError=true)] public static extern System.IntPtr GetThreadDesktop(uint id);
[DllImport("user32.dll", SetLastError=true)] public static extern System.IntPtr OpenInputDesktop(uint flags, bool inherit, uint access);
[DllImport("user32.dll", SetLastError=true, CharSet=CharSet.Unicode)] public static extern bool GetUserObjectInformation(System.IntPtr h, int index, System.Text.StringBuilder info, int length, out int needed);
[DllImport("kernel32.dll")] public static extern uint GetCurrentThreadId();
'@
function Get-DesktopName([IntPtr]$handle) {
    $name = New-Object System.Text.StringBuilder 256
    $needed = 0
    if (-not [XsxDesk.Native]::GetUserObjectInformation($handle, 2, $name, 512, [ref]$needed)) { return '' }
    $name.ToString()
}
$own = Get-DesktopName ([XsxDesk.Native]::GetThreadDesktop([XsxDesk.Native]::GetCurrentThreadId()))
$inputDesktop = Get-DesktopName ([XsxDesk.Native]::OpenInputDesktop(0, $false, 0x0001))
if (-not $own -or $own -ne $inputDesktop) {
    Write-Output "Abbruch: Diese Sitzung laeuft auf Desktop '$own', sichtbar ist '$inputDesktop'. Bitte im eigenen Desktop starten."
    exit 2
}
$busy = Get-CimInstance Win32_Process | Where-Object { $_.Name -in 'game_scarlett_master.exe', 'xsx_launcher.exe' }
if ($busy) {
    $busy | Select-Object ProcessId, Name | Format-Table | Out-String | Write-Output
    Write-Output 'Abbruch: Es laeuft bereits eine Spiel- oder Launcherinstanz.'
    exit 183
}
$repo = (Get-Item -LiteralPath (Join-Path $PSScriptRoot '../../..')).FullName
Set-Location $repo
$tag = "audit_pkt25_${Suffix}_" + [DateTimeOffset]::UtcNow.ToUnixTimeMilliseconds()
Write-Output "Desktop $own, RunTag $tag"
$shader = 'CS_BatchCullPreSkinnedMeshlets_ParaboloidShadows_b589f3cd_Wrapped'
$families = 'CS_RaytracingResolve_,CS_GatherRaymarchedLocalLightsClassified,CS_DummyResolve_,CS_GenerateShadowMasks_,CS_ResolveScreenSpace_,CS_RayMiss_,VS_TiledLighting_'
$env:XSX_COMPUTE_BUFFER_ALIASES = 'auto'
$env:XSX_CAPTURE_WORLD_FRAME = '0'
$env:XSX_SCREENSHOT_INTERVAL_MS = '60000'
$env:XSX_CAPTURE_FRAME_PROGRAM = 'MS_VS_TransformTerrainNormalTint_,MS_VS_TransformD_,CS_HorizonVehicleLightCulling_'
$env:XSX_CAPTURE_COMPILING_PSO_PROGRAM = 'CS_HorizonVehicleLightCulling_'
$env:XSX_CAPTURE_WORLD_DRAW_PROGRAM = 'MS_VS_TransformD_c5fd36bb_Wrapped'
$env:XSX_REUSE_ADDRESS_UPLOADS = '0'
$env:XSX_MAPPED_ROOT_SRV = '1'
$env:XSX_PROBE_MESH_ROOT_SRV = '0'
$env:XSX_PROFILE_TEXTURE_RANGES = '0'
$env:XSX_PROFILE_ADDRESS_SRVS = '1'
$root = Join-Path $repo 'tools/diagnostics/geometry'
$watch = Start-Job -ArgumentList $root, $tag -ScriptBlock {
    param($dir, $run)
    & (Join-Path $dir 'watch_diagnostic_budget.ps1') -RunTag $run -LimitMiB 512 -DurationSeconds 975
}
try {
    # No stop program: the shadow list is submitted, and the probe copies its inputs at the dispatch.
    $argsForRun = @{
        RunTag = $tag
        ShaderCacheDirectory = 'logs/orchestrator_runtime_cache_c4070343b87596ea'
        StopPrograms = ''
        ProbePrograms = $shader
        CaptureDrawProgram = ''
        ExecuteCapturedDraw = $true
        ApplyPlacedViews = $true
        TimeoutMs = $TimeoutMs
        RequiredWarmupPrograms = $families
    }
    & (Join-Path $root 'controlled_geometry.ps1') @argsForRun
} finally {
    Stop-Job $watch
    Remove-Job $watch
}
