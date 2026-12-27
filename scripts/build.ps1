# 一键构建宿主部分：拉齐锁定的上游与 fork → 用 devenv.com 编 VMware-vGPU.slnx（增量）→ 按需测试、打包、登记。
#
#   scripts\build.ps1                 本地构建（产物在 target\ 下，映像劫持指向构建树）
#   scripts\build.ps1 -Test           再跑上游 Reims 的单元测试（nextest，-TestProfile ci 跳过要 GPU 的）与安装、更新、新建虚拟机向导的自测
#   scripts\build.ps1 -Dist           发布构建（上游 release 配置：thin LTO、不增量）并打包到 artifacts\dist\
#   scripts\build.ps1 -Dist -Guest <客体包.zip 或目录>
#                                     再并入客体 kext（CI 的 guest-x86_64 产物），出完整的包与安装程序
#                                     VMware-vGPU-<版本>-setup.exe（与 CI 发布的一样）
#   scripts\build.ps1 -Register       登记映像劫持，指向构建树（或 -Dist 时指向打好的包）
#   scripts\build.ps1 -Unpark         交流电下关掉核心停放（客体声音不撕裂，见 README“声音”）
#
# -Register 与 -Unpark 经 vgpu-setup.exe 做：它要管理员时自己弹 UAC，提权的那份把结果转回来。
# 虚拟机开着也能编：被 vmx 占用的产物会先挪进 target\inuse\。
[CmdletBinding(PositionalBinding = $false)]
param(
    [switch]$Dist,
    [switch]$Test,
    [string]$TestProfile = 'default',
    [string]$Guest,
    [switch]$Register,
    [switch]$Unpark,
    [switch]$NoBootstrap
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot

# vgpu-setup / vgpu-update 是窗口程序：经管道才会等它退出、拿到它的输出与退出码。
function Invoke-Tool([string]$exe, [string[]]$toolArgs) {
    $text = & $exe @toolArgs 2>&1 | Out-String
    if ($text.Trim()) { Write-Host $text.Trim() }
    if ($LASTEXITCODE) { throw "$(Split-Path -Leaf $exe) $($toolArgs -join ' ') 失败（$LASTEXITCODE）" }
}

function Find-VisualStudio {
    $missing = @()
    if (-not (Get-Command git -ErrorAction SilentlyContinue)) { $missing += 'Git：https://git-scm.com/download/win' }
    if (-not (Get-Command rustup -ErrorAction SilentlyContinue)) { $missing += 'rustup（Rust）：https://rustup.rs' }
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = if (Test-Path $vswhere) {
        & $vswhere -latest -products * -version '[18.0,)' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    }
    if (-not $vs) {
        $missing += 'Visual Studio 2026，勾选“使用 C++ 的桌面开发”（v145 工具集与 Windows SDK）：https://visualstudio.microsoft.com/'
    }
    if ($missing) { throw "缺少构建环境，请先安装：`n  $($missing -join "`n  ")" }
    $vs
}

function Invoke-Cargo([string]$dir, [string[]]$cargoArgs) {
    Push-Location $dir
    try {
        cargo @cargoArgs
        if ($LASTEXITCODE) { throw "cargo $($cargoArgs -join ' ') 失败（$LASTEXITCODE）" }
    } finally { Pop-Location }
}

Push-Location $root
try {
    $vs = Find-VisualStudio
    if (-not $NoBootstrap) { & "$PSScriptRoot\bootstrap.ps1" }
    # 上游锁定的 nightly 先装好：解决方案里两个 cargo 工程并行构建，各自让 rustup 现装会撞车。
    $channel = (Select-String -LiteralPath 'reims-vgpu\rust-toolchain.toml' -Pattern '^\s*channel\s*=\s*"([^"]+)"').Matches[0].Groups[1].Value
    if (-not ((rustup toolchain list) -match "^$([regex]::Escape($channel))-")) {
        rustup toolchain install $channel --profile minimal --component rustfmt,clippy
        if ($LASTEXITCODE) { throw "装 Rust $channel 失败" }
    }
    $devenv = Join-Path $vs 'Common7\IDE\devenv.com'
    New-Item -ItemType Directory -Force 'artifacts\tmp' | Out-Null

    # 解决方案：Detours、vmx-launcher、gpu-select、vgpu-update、vgpu-setup、new-macos-vm、vmx-loader、vmx-shim（MSBuild 增量），
    # reims-vgpu-c 与 reims-vmware-host（cargo 增量）。
    $buildLog = 'artifacts\tmp\build-slnx.log'
    & $devenv 'VMware-vGPU.slnx' /Build 'Release|x64' /Out $buildLog | Out-Host
    if ($LASTEXITCODE) { throw "VMware-vGPU.slnx 构建失败，见 $buildLog" }

    if ($Test) {
        & "$PSScriptRoot\test-reims.ps1" -Profile $TestProfile
        # 更新程序自测（版本比较、发布信息与清单解析、就地替换与失败倒回）；
        # 安装程序自测（参数转义、记录协议、安装包的打包与解包核对）。
        Invoke-Tool "$root\target\vmx-launcher\vgpu-update.exe" @('--self-test')
        Invoke-Tool "$root\target\vmx-launcher\vgpu-setup.exe" @('--self-test')
        # 新建虚拟机向导自测（认 VMware 向导的那行字、版本列表、脚本的参数、重试从哪步接着做、子进程的输出与输入）。
        Invoke-Tool "$root\target\vmx-launcher\new-macos-vm.exe" @('--self-test')
    }

    $setupExe = "$root\target\vmx-launcher\vgpu-setup.exe"
    if ($Dist) {
        # 发布构建的 Rust 部分另放 target\*-dist，不打乱本地增量的缓存。
        & "$PSScriptRoot\build-reims.ps1" -Dist -NoBootstrap
        $env:CARGO_PROFILE_RELEASE_INCREMENTAL = 'false'
        try {
            Invoke-Cargo "$root\host\reims-vmware-host" @('build', '--release', '--locked', '--target-dir', "$root\target\vmware-host-dist")
        } finally { $env:CARGO_PROFILE_RELEASE_INCREMENTAL = $null }

        $version = (git describe --tags --always --dirty 2>$null)
        if (-not $version) { $version = 'dev' }
        $name = "VMware-vGPU-$version-windows-x64"
        $out = Join-Path $root "artifacts\dist\$name"
        if (Test-Path $out) { Remove-Item -Recurse -Force $out }
        New-Item -ItemType Directory -Force "$out\shim" | Out-Null
        # 平铺在一个目录：启动器看到旁边有 reims-vmware-host.exe 就全在本目录找（host_spawn.h 的 LoadConfig）。
        $files = [ordered]@{
            'target\vmx-launcher\vmx-launcher.exe'              = '.'
            'target\vmx-launcher\vmx-loader.dll'                = '.'
            'target\vmx-launcher\gpu-select.exe'                = '.'
            'target\vmx-launcher\vgpu-update.exe'               = '.'
            'target\vmx-launcher\vgpu-setup.exe'                = '.'
            'target\vmx-launcher\new-macos-vm.exe'              = '.'
            'target\vmware-host-dist\release\reims_vmx.dll'     = '.'
            'target\vmware-host-dist\release\reims-vmware-host.exe' = '.'
            'target\reims-dist\release\reims_vgpu_c.dll'        = '.'
            'target\vmx-shim\wtsapi32.dll'                      = 'shim'
        }
        foreach ($f in $files.Keys) { Copy-Item -LiteralPath $f -Destination (Join-Path $out $files[$f]) }
        # 说明与本项目的许可证（README 中英两份；许可证文本在 LICENSES\）。
        Copy-Item README.md, README.zh-CN.md, LICENSE $out
        Copy-Item -Recurse LICENSES "$out\LICENSES"
        # 建虚拟机与无人值守安装：脚本、reims-util、unlocker、OpenCore 的合并配置、恢复环境与首次开机的脚本。
        # 布局同源码树（脚本按 scripts\ 的上一级找 guest\），客体包 guest-x86_64 解压到同一目录即成 guest\ 下的 kext。
        # 脚本都能在 Windows 自带的 PowerShell 5.1 下跑；解锁、登记与核心停放在 vgpu-setup.exe 里。
        New-Item -ItemType Directory -Force "$out\scripts\unlocker", "$out\guest\opencore", "$out\guest\vmware-setup" | Out-Null
        foreach ($f in 'new-vm.ps1', 'install-macos-vm.ps1', 'make-opencore.ps1', 'refresh-bootdisk.ps1', 'common.psm1', 'vnc.psm1', 'reims-util.psm1') {
            Copy-Item -LiteralPath "scripts\$f" -Destination "$out\scripts\"
        }
        Import-Module "$PSScriptRoot\reims-util.psm1" -Force
        Copy-Item -LiteralPath (Get-ReimsUtil) -Destination "$out\scripts\reims-util.exe"
        $unlocker = & "$PSScriptRoot\unlocker.ps1" -Build
        Copy-Item -Recurse "$unlocker\windows", "$unlocker\iso" "$out\scripts\unlocker\"
        Copy-Item guest\opencore\*.plist "$out\guest\opencore\"
        Copy-Item guest\vmware-setup\* "$out\guest\vmware-setup\"
        # 包里的 .ps1/.psm1 存成带 BOM 的 UTF-8：Windows PowerShell 5.1 不认无 BOM 的 UTF-8，中文会乱。
        Get-ChildItem -Path $out -Recurse -File -Include *.ps1, *.psm1 | ForEach-Object {
            [IO.File]::WriteAllText($_.FullName, [IO.File]::ReadAllText($_.FullName), [Text.UTF8Encoding]::new($true))
        }
        # 随包附上被链接进来的上游的许可证。不叫 licenses：Windows 不分大小写，会与本项目的 LICENSES\ 合成一个目录。
        New-Item -ItemType Directory -Force "$out\third-party-licenses" | Out-Null
        foreach ($l in @(
                @('reims-vgpu', 'LICENSE*'), @('metal2vulkan', 'LICENSE*'), @('Detours', 'LICENSE*'), @('reims-util', 'LICENSE*'))) {
            Get-ChildItem -Path $l[0] -Filter $l[1] -File -ErrorAction SilentlyContinue |
                ForEach-Object { Copy-Item $_.FullName "$out\third-party-licenses\$($l[0])-$($_.Name)" }
        }
        Copy-Item "$unlocker\LICENSE" "$out\third-party-licenses\unlocker-LICENSE"
        Copy-Item -Recurse reims-util\LICENSES "$out\third-party-licenses\reims-util-LICENSES"
        # 版本：标签构建是 vX.Y.Z，vgpu-update 只认这种包为发布包、才更新它；别的（git describe 带提交号）不更新。
        # 也是启动器判断虚拟机引导盘是否该按本包重做的依据（OpenCore.stamp）。
        [IO.File]::WriteAllText("$out\VERSION", "$version`r`n", [Text.UTF8Encoding]::new($false))
        $sums = Get-ChildItem -Recurse -File $out | Sort-Object FullName | ForEach-Object {
            '{0}  {1}' -f (Get-FileHash -Algorithm SHA256 $_.FullName).Hash.ToLower(),
                $_.FullName.Substring($out.Length + 1).Replace('\', '/')
        }
        Set-Content -Encoding utf8 "$out\SHA256SUMS" $sums
        $zip = "$out.zip"
        if (Test-Path $zip) { Remove-Item -Force $zip }
        $setupExe = "$out\vgpu-setup.exe"
        if (-not $Guest) {
            # 只有宿主部分（CI 的 host-windows-x64 产物；release 再并入客体包、加顶层目录）。
            Compress-Archive -Path "$out\*" -DestinationPath $zip
            "打包：$zip（SHA256 $((Get-FileHash -Algorithm SHA256 $zip).Hash.ToLower())）"
        } else {
            # 同 CI 的 release：客体包的 guest\（自带 guest\SHA256SUMS）落进宿主包的 guest\，连顶层目录一起打成 zip，
            # 再接在 vgpu-setup.exe 后面成安装程序（格式见 host\setup\setup_core.cpp 的 MakeSetup）。
            if (Test-Path -LiteralPath $Guest -PathType Container) {
                $from = if (Test-Path -LiteralPath "$Guest\guest" -PathType Container) { "$Guest\guest" } else { $Guest }
                Copy-Item -Recurse -Force "$from\*" "$out\guest\"
            } else {
                Expand-Archive -LiteralPath $Guest -DestinationPath $out -Force
            }
            if (-not (Test-Path "$out\guest\SHA256SUMS")) { throw "$Guest 不像客体包（没有 guest\SHA256SUMS）" }
            Compress-Archive -Path $out -DestinationPath $zip
            $setupOut = Join-Path $root "artifacts\dist\VMware-vGPU-$version-setup.exe"
            Invoke-Tool $setupExe @('--make-setup', '--zip', $zip, '--out', $setupOut, '--version', $version)
            foreach ($f in $zip, $setupOut) { "打包：$f（SHA256 $((Get-FileHash -Algorithm SHA256 $f).Hash.ToLower())）" }
        }
    }

    if ($Register) { Invoke-Tool $setupExe @('--register') }
    if ($Unpark) { Invoke-Tool $setupExe @('--unpark') }
} finally {
    Pop-Location
}
