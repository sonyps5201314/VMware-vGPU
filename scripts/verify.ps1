param(
    [switch]$WithWireVM,
    [switch]$CheckTahoe,
    [switch]$CheckRunningTahoe,
    [switch]$CheckDisplay,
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
    if ($CheckRunningTahoe -and $CheckTahoe) { throw '首次启动前检查和运行中检查不可同时指定' }
    $env:TEMP = (New-Item -ItemType Directory -Force '.\artifacts\tmp').FullName
    $env:TMP = $env:TEMP
    $run = (New-Item -ItemType Directory -Path ("artifacts\verify-" + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))).FullName
    Write-Output $run
    & "$PSScriptRoot\build-encoder.ps1"
    Copy-Item -LiteralPath 'artifacts\vs-encoder.log' -Destination $run
    Invoke-VgpuCheck 'format' cargo @('fmt','--check')
    Invoke-VgpuCheck 'clippy' cargo @('clippy','--locked','--all-targets','--','-D','warnings')
    Invoke-VgpuCheck 'tests' cargo @('test','--locked','--all-targets')
    Invoke-VgpuCheck 'driver-state' python @('-X','utf8','scripts/test_driver_state.py')
    Invoke-VgpuCheck 'metal-readback' python @('-X','utf8','scripts/test_metal_readback.py')
    Invoke-VgpuCheck 'guest-tests' cargo @('test','--locked','--manifest-path','guest-macos/Cargo.toml','--target-dir','target/guest')
    Invoke-VgpuCheck 'guest-clippy' cargo @('clippy','--locked','--manifest-path','guest-macos/Cargo.toml','--target-dir','target/guest','--all-targets','--','-D','warnings')
    Invoke-VgpuCheck 'release' cargo @('build','--locked','--release')
    Invoke-VgpuCheck 'client' cargo @('build','--locked','--release','--manifest-path','guest-macos/Cargo.toml','--target-dir','target/guest')
    $i=0
    foreach ($filter in $Gpu) {
        Invoke-VgpuCheck "offscreen-$i" '.\target\release\offscreen.exe' @($filter)
        $i++
    }
    Invoke-VgpuCheck 'ring' '.\target\release\ring.exe' @()
    Invoke-VgpuCheck 'loopback' python @('-X','utf8','scripts/client_test.py')
    Invoke-VgpuCheck 'capture' python @('-X','utf8','scripts/tahoe_probe.py','--loopback')
    Invoke-VgpuCheck 'queue-stream' python @('-X','utf8','scripts/queue_test.py',$run)
    Invoke-VgpuCheck 'buffer-lifecycle' python @('-X','utf8','scripts/buffer_test.py',$run)
    Invoke-VgpuCheck 'display-return' python @('-X','utf8','scripts/display_test.py',$run)
    Invoke-VgpuCheck 'stream' python @('-X','utf8','scripts/stream_test.py')
    Invoke-VgpuCheck 'transport' python @('-X','utf8','scripts/transport_test.py','--profile','release','--loops',"$Loops")
    Copy-Item -LiteralPath 'artifacts\transport.json','artifacts\client-test.log','artifacts\stream.json','artifacts\stream-host.log' -Destination $run
    if ($CheckTahoe) {
        Invoke-VgpuCheck 'tahoe' python @('-X','utf8','scripts/prepare_tahoe.py','--verify')
        Invoke-VgpuCheck 'guest-iso' '.\artifacts\cross\Scripts\python.exe' @('-X','utf8','scripts/guest_iso.py','--verify')
    }
    if ($CheckRunningTahoe) {
        Invoke-VgpuCheck 'kext-approval' '.\artifacts\ssh-env\Scripts\python.exe' @('-X','utf8','-m','unittest','discover','-s','scripts','-p','test_tahoe_approval.py')
        Invoke-VgpuCheck 'queue-isolation' '.\artifacts\ssh-env\Scripts\python.exe' @('-X','utf8','-m','unittest','discover','-s','scripts','-p','test_queue_isolation.py')
        Invoke-VgpuCheck 'argument-buffers' '.\artifacts\ssh-env\Scripts\python.exe' @('-X','utf8','-m','unittest','discover','-s','scripts','-p','test_metal_arguments.py')
        Invoke-VgpuCheck 'metal-depth' '.\artifacts\ssh-env\Scripts\python.exe' @('-X','utf8','-m','unittest','discover','-s','scripts','-p','test_metal_depth.py')
        Invoke-VgpuCheck 'boot-trace' '.\artifacts\ssh-env\Scripts\python.exe' @('-X','utf8','-m','unittest','discover','-s','scripts','-p','test_boot_trace.py')
        Invoke-VgpuCheck 'graphics-control' '.\artifacts\ssh-env\Scripts\python.exe' @('-X','utf8','-m','unittest','discover','-s','scripts','-p','test_graphics_control.py')
        Invoke-VgpuCheck 'display-completions' '.\artifacts\ssh-env\Scripts\python.exe' @('-X','utf8','-m','unittest','discover','-s','scripts','-p','test_display_completions.py')
        Invoke-VgpuCheck 'prelogin' '.\artifacts\ssh-env\Scripts\python.exe' @('-X','utf8','-m','unittest','discover','-s','scripts','-p','test_prelogin.py')
        Invoke-VgpuCheck 'core-animation' '.\artifacts\ssh-env\Scripts\python.exe' @('-X','utf8','-m','unittest','discover','-s','scripts','-p','test_core_animation.py')
        Invoke-VgpuCheck 'tahoe-runtime' python @('-X','utf8','scripts/tahoe_runtime.py','--require-running')
    }
    if ($CheckRunningTahoe -or $CheckDisplay) {
        Invoke-VgpuCheck 'darwin-clippy' cargo @('clippy','--manifest-path','guest-macos/Cargo.toml','--target-dir','target/guest','--target','x86_64-apple-darwin','--release','--locked','--','-D','warnings')
        $addresses = @(Get-NetIPAddress -InterfaceAlias 'VMware Network Adapter VMnet8' -AddressFamily IPv4 | Select-Object -ExpandProperty IPAddress)
        if ($addresses.Count -ne 1) { throw '无法唯一确定 VMnet8 宿主地址' }
        if ($CheckRunningTahoe) {
            Invoke-VgpuCheck 'finder-iso' '.\artifacts\cross\Scripts\python.exe' @('-X','utf8','scripts/finder_iso.py','--verify',"$($addresses[0]):43726")
        }
        if ($CheckDisplay) {
            Invoke-VgpuCheck 'display-iso' '.\artifacts\cross\Scripts\python.exe' @('-X','utf8','scripts/finder_iso.py','--verify','--display',"$($addresses[0]):43726")
        }
    }
    if ($WithWireVM) {
        Invoke-VgpuCheck 'efi-clippy' cargo @('clippy','--locked','--release','--manifest-path','guest-probe/Cargo.toml','--target','x86_64-unknown-uefi','--target-dir','target/efi','--','-D','warnings')
        Invoke-VgpuCheck 'firmware' cargo @('build','--locked','--release','--manifest-path','guest-probe/Cargo.toml','--target','x86_64-unknown-uefi','--target-dir','target/efi')
        Invoke-VgpuCheck 'wire' python @('-X','utf8','scripts/wire_vm.py')
        $wire = Get-Content -LiteralPath (Join-Path $run 'wire.log') | Where-Object { $_ -match '\\artifacts\\wire-[0-9]+$' } | Select-Object -First 1
        if (-not $wire) { throw '找不到该次启动的回读文件夹' }
        foreach ($item in 'readback.png','texture.png','draw.json','frame-2.bgra','frame-3.bgra','frame-4.bgra','frame-5.bgra','frame-6.bgra','frame-7.bgra') {
            Copy-Item -LiteralPath (Join-Path $wire $item) -Destination $run
        }
    }
    $files = @('target\release\guest-host.exe','target\release\bridge.exe','target\release\offscreen.exe','target\release\ring.exe','target\reims\release\reims_vgpu_c.dll','target\guest\release\vgpu-guest.exe')
    $files += 'target\encoder\windows\vgpu_encoder.lib','reims-vgpu\guest\bundle\src\RgfxEncoder.cpp'
    $files += 'reims-vgpu\crates\reims-vgpu-vulkan\metallibs\depth_denormals.metallib'
    $files += 'target\guest\release\queue-guest.exe','target\guest\release\buffer-guest.exe'
    if ($CheckTahoe -or $CheckRunningTahoe) { $files += 'target\encoder\darwin\libvgpu_encoder.a' }
    if ($CheckRunningTahoe) { $files += 'artifacts\Tahoe-Probe.iso','target\guest\x86_64-apple-darwin\release\vgpu-guest' }
    if ($CheckDisplay) { $files += 'artifacts\Tahoe-Display.iso','target\display\x86_64-apple-darwin\release\vgpu-guest' }
    if ($WithWireVM) { $files += 'target\efi\x86_64-unknown-uefi\release\vgpu-efi-probe.efi' }
    if ($CheckTahoe) { $files += 'F:\Virtual Machines\VMware-vGPU-Tahoe26\Tahoe-Client.iso','target\guest\x86_64-apple-darwin\release\vgpu-guest' }
    $hashes = Get-FileHash -LiteralPath $files | Select-Object Path,Hash
    [ordered]@{revision=(git rev-parse HEAD); worktree=@(git status --short); gpu=$Gpu; loops=$Loops; wire=[bool]$WithWireVM; tahoeInitial=[bool]$CheckTahoe; tahoeRunning=[bool]$CheckRunningTahoe; displayIso=[bool]$CheckDisplay; hashes=$hashes} |
        ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $run 'passed.json') -Encoding utf8
    Write-Output "检查通过，记录在 $run"
} finally {
    $env:TEMP=$oldTemp
    $env:TMP=$oldTmp
    Pop-Location
}
