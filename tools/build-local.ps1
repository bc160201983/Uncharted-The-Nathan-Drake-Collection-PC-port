param(
    [switch]$GpuOnly
)

# Local Windows build using the same MSYS2 CLANG64 toolchain as CI.
#   pwsh tools/build-local.ps1            full runtime + capabilities executable
#   pwsh tools/build-local.ps1 -GpuOnly   fast compile/link of libgow3gpu.a only
#
# The script records the FSR-Vulkan patch-series fingerprint after a successful configure/build.
# Stacked patches can overlap later patch context, so on the next run the stamp lets build.sh skip
# its per-patch reverse checks on an already-patched submodule without touching object timestamps.

$ErrorActionPreference = 'Continue'
$repo = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
$candidates = @(
    $env:MSYS2_ROOT,
    (Join-Path $env:USERPROFILE 'scoop\apps\msys2\current'),
    'C:\msys64'
) | Where-Object { $_ -and (Test-Path (Join-Path $_ 'usr\bin\bash.exe')) }
if (-not $candidates) {
    Write-Host 'MSYS2 not found. Install it (scoop install msys2) or set MSYS2_ROOT.' -ForegroundColor Red
    exit 2
}
$msysRoot = (Resolve-Path ($candidates | Select-Object -First 1)).Path
$bash = Join-Path $msysRoot 'usr\bin\bash.exe'

function Convert-ToMsysPath([string]$path) {
    $full = [System.IO.Path]::GetFullPath($path)
    if ($full -match '^([A-Za-z]):\\(.*)$') {
        return '/' + $Matches[1].ToLowerInvariant() + '/' + ($Matches[2] -replace '\\', '/')
    }
    return $full -replace '\\', '/'
}

$fsr = Join-Path $repo 'gow3_pc\gpu\third_party\fsr-vulkan'
$patchDir = Join-Path $repo 'gow3_pc\gpu\patches\fsr-vulkan'
$stamp = Join-Path $repo 'gow3_pc\out\.fsr-patches.sha256'
$fingerprint = $null
$skipPatches = $false

if ((Test-Path (Join-Path $fsr '.git')) -or (Test-Path (Join-Path $fsr 'CMakeLists.txt'))) {
    $head = (& git -C $fsr rev-parse HEAD 2>$null | Select-Object -First 1)
    $patchLines = Get-ChildItem $patchDir -Filter '*.patch' | Sort-Object Name | ForEach-Object {
        $_.Name + ':' + (Get-FileHash $_.FullName -Algorithm SHA256).Hash
    }
    if ($head) {
        $fingerprint = ($head.Trim() + "`n" + ($patchLines -join "`n"))
        if ((Test-Path $stamp) -and ((Get-Content $stamp -Raw).Trim() -eq $fingerprint.Trim())) {
            $skipPatches = $true
        } else {
            $dirty = (& git -C $fsr status --porcelain 2>$null | Select-Object -First 1)
            if ($dirty) {
                Write-Host 'Resetting FSR-Vulkan submodule to apply the current local patch series...'
                & git -C $fsr checkout -- . | Out-Null
            }
        }
    }
}

$env:MSYSTEM = 'CLANG64'
$env:CHERE_INVOKING = '1'
$assignments = @(
    "MSYS2_ROOT='$(Convert-ToMsysPath $msysRoot)'",
    'GOW3_LTO=OFF'
)
if ($GpuOnly) { $assignments += 'GOW3_TARGET=gow3gpu' }
if ($skipPatches) { $assignments += 'GOW3_SKIP_FSR_PATCHES=1' }
$workDir = Convert-ToMsysPath (Join-Path $repo 'gow3_pc')
$command = "cd '$workDir' && $($assignments -join ' ') ./build.sh"

Write-Host "Local build ($(if ($GpuOnly) { 'gow3gpu' } else { 'full runtime' })) using $msysRoot"
& $bash -lc $command
$code = $LASTEXITCODE
if ($code -ne 0) {
    $log = Join-Path $repo 'gow3_pc\out\gpu-build.log'
    if (Test-Path $log) {
        Write-Host '--- gpu-build.log tail ---' -ForegroundColor Yellow
        Get-Content $log -Tail 30 | ForEach-Object { Write-Host $_ }
    }
    Write-Host "Local build failed (exit $code)." -ForegroundColor Red
    exit $code
}

if ($fingerprint -and -not $skipPatches) {
    New-Item -ItemType Directory -Force -Path (Split-Path $stamp) | Out-Null
    Set-Content -Path $stamp -Value $fingerprint -Encoding ASCII
}
if ($GpuOnly) {
    Write-Host "Local compile OK: $repo\gow3_pc\out\gpu\libgow3gpu.a"
} else {
    Write-Host "Local build OK: $repo\gow3_pc\out\gow3-probe.exe"
}
