param(
    [switch]$WithWireVM,
    [switch]$CheckTahoe,
    [string[]]$Gpu = @("NVIDIA","Intel"),
    [ValidateRange(1,10000)][int]$Loops = 100
)
$ErrorActionPreference = 'Stop'
Push-Location (Split-Path -Parent $PSScriptRoot)
$oldTemp = $env:TEMP
$oldTmp = $env:TMP

function Invoke-VgpuCheck([string]$Label, [string]$Exe, [string[]]$Arguments) {
    Write-Output "检查 $Label"
    $log = Join-Path $run "$Label.log"
    & $Exe @Arguments 2>&1 | Tee-Object -FilePath $log | Where-Object { $_ -notmatch '^reims-vgpu: ' } | Select-Object -Last 6
    if ($LASTEXITCODE -ne 0) { throw "$Label 失败，见 $log" }
}
try {
    $env:TEMP = (New-Item -ItemType Directory -Force '.\artifacts\tmp').FullName
    $env:TMP = $env:TEMP
    $run = (New-Item -ItemType Directory -Path ("artifacts\verify-" + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))).FullName
    Write-Output $run
    Invoke-VgpuCheck 'format' cargo @('fmt','--check')
    Invoke-VgpuCheck 'clippy' cargo @('clippy','--locked','--all-targets','--','-D','warnings')
    Invoke-VgpuCheck 'tests' cargo @('test','--locked','--all-targets')
    Invoke-VgpuCheck 'guest-tests' cargo @('test','--locked','--manifest-path','guest-macos/Cargo.toml','--target-dir','target/guest')
    Invoke-VgpuCheck 'release' cargo @('build','--locked','--release')
    Invoke-VgpuCheck 'client' cargo @('build','--locked','--release','--manifest-path','guest-macos/Cargo.toml','--target-dir','target/guest')
    $i=0
    foreach ($filter in $Gpu) {
        Invoke-VgpuCheck "offscreen-$i" '.\target\release\offscreen.exe' @($filter)
        $i++
    }
    Invoke-VgpuCheck 'ring' '.\target\release\ring.exe' @()
    Invoke-VgpuCheck 'loopback' python @('-X','utf8','scripts/client_test.py')
    Invoke-VgpuCheck 'transport' python @('-X','utf8','scripts/transport_test.py','--profile','release','--loops',"$Loops")
    Copy-Item -LiteralPath 'artifacts\transport.json','artifacts\client-test.log' -Destination $run
    if ($CheckTahoe) {
        Invoke-VgpuCheck 'tahoe' python @('-X','utf8','scripts/prepare_tahoe.py','--verify')
    }
    if ($WithWireVM) {
        Invoke-VgpuCheck 'firmware' cargo @('build','--locked','--release','--manifest-path','guest-probe/Cargo.toml','--target','x86_64-unknown-uefi','--target-dir','target/efi')
        Invoke-VgpuCheck 'wire' python @('-X','utf8','scripts/wire_vm.py')
    }
    $files = @('target\release\guest-host.exe','target\release\bridge.exe','target\release\offscreen.exe','target\release\ring.exe','target\reims\release\reims_vgpu_c.dll','target\guest\release\vgpu-guest.exe')
    if ($WithWireVM) { $files += 'target\efi\x86_64-unknown-uefi\release\vgpu-efi-probe.efi' }
    if ($CheckTahoe) { $files += 'F:\Virtual Machines\VMware-vGPU-Tahoe26\Tahoe-Client.iso' }
    $hashes = Get-FileHash -LiteralPath $files | Select-Object Path,Hash
    [ordered]@{revision=(git rev-parse HEAD); worktree=@(git status --short); gpu=$Gpu; loops=$Loops; wire=[bool]$WithWireVM; tahoeInitial=[bool]$CheckTahoe; hashes=$hashes} |
        ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $run 'passed.json') -Encoding utf8
    Write-Output "检查通过，记录在 $run"
} finally {
    $env:TEMP=$oldTemp
    $env:TMP=$oldTmp
    Pop-Location
}
