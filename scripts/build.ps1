# 一键构建宿主部分：拉齐锁定的上游与 fork → 用 devenv.com 编 VMware-vGPU.slnx（增量）→ 按需测试、打包、登记。
#
#   scripts\build.ps1                 本地构建（产物在 target\ 下，映像劫持指向构建树）
#   scripts\build.ps1 -Test           再跑上游 Reims 的单元测试（nextest，-TestProfile ci 跳过要 GPU 的）与安装、更新、新建虚拟机向导的自测
#   scripts\build.ps1 -SelfTest       只跑安装、更新、新建虚拟机向导的自测（CI 的 Reims 单元测试在另一个作业里并行跑）
#   scripts\build.ps1 -Dist           发布构建（上游 release 配置：thin LTO、不增量）并打包到 artifacts\dist\。
#                                     Rust 部分（Reims、reims-vmware-host、reims-util）与 unlocker 在后台与解决方案并行编，
#                                     各只按发布配置编一遍（进 target\*-dist）；构建树的 target\reims、target\vmware-host
#                                     这时不更新：之后要用构建树，再跑一次不带 -Dist 的
#   scripts\build.ps1 -Dist -ReimsArtifact <产物名>
#                                     CI 用：Reims 不在这里编，取同一次 run 里 windows-reims 作业上传的 reims_vgpu_c.dll
#                                     （scripts\ci-fetch-artifact.ps1 在后台等它出现），两边各占一台机器、并行
#   scripts\build.ps1 -Dist -Guest <客体包.zip 或目录>
#                                     再并入客体 kext（CI 的 guest-x86_64 产物），出完整的包与安装程序
#                                     VMware-vGPU-<版本>-setup.exe（与 CI 发布的一样）
#   scripts\build.ps1 -ToolchainOnly  只装上游 Reims 锁定的 nightly（CI 在 rust-cache 之前用）
#   scripts\build.ps1 -Register       登记映像劫持，指向构建树（或 -Dist 时指向打好的包）
#   scripts\build.ps1 -Unpark         交流电下关掉核心停放（客体声音不撕裂，见 README“声音”）
#
# -Register 与 -Unpark 经 vgpu-setup.exe 做：它要管理员时自己弹 UAC，提权的那份把结果转回来。
# 虚拟机开着也能编：被 vmx 占用的产物会先挪进 target\inuse\。
[CmdletBinding(PositionalBinding = $false)]
param(
    [switch]$Dist,
    [switch]$Test,
    [switch]$SelfTest,
    [string]$TestProfile = 'default',
    [string]$Guest,
    [string]$ReimsArtifact,
    [switch]$Register,
    [switch]$Unpark,
    [switch]$NoBootstrap,
    [switch]$ToolchainOnly
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot

# vgpu-setup 是窗口程序：经管道才会等它退出、拿到它的输出与退出码。
function Invoke-Tool([string]$exe, [string[]]$toolArgs) {
    $text = & $exe @toolArgs 2>&1 | Out-String
    if ($text.Trim()) { Write-Host $text.Trim() }
    if ($LASTEXITCODE) { throw "$(Split-Path -Leaf $exe) $($toolArgs -join ' ') 失败（$LASTEXITCODE）" }
}

# 在后台另起一个 PowerShell 跑一段命令（环境同本脚本，与在这里直接跑一样），输出写进 artifacts\tmp\build-<名>.log。
# Wait-Background 等它结束、把日志打出来，失败就抛错；返回输出的最后一行。
$script:background = @()
function Start-Background([string]$name, [string]$command) {
    $log = Join-Path $root "artifacts\tmp\build-$name.log"
    $enc = [Convert]::ToBase64String([Text.Encoding]::Unicode.GetBytes("`$ErrorActionPreference = 'Stop'; $command"))
    $p = Start-Process -FilePath (Get-Process -Id $PID).Path -NoNewWindow -PassThru -WorkingDirectory $root `
        -ArgumentList "-NoLogo -NoProfile -NonInteractive -EncodedCommand $enc" `
        -RedirectStandardOutput $log -RedirectStandardError "$log.err"
    $null = $p.Handle   # 先拿住句柄：不然它退出后读不到 ExitCode
    $job = [pscustomobject]@{ Name = $name; Process = $p; Log = $log }
    $script:background += $job
    $job
}
function Wait-Background($job) {
    $job.Process.WaitForExit()
    $lines = @(Get-Content -LiteralPath $job.Log -ErrorAction SilentlyContinue)
    Write-Host "== $($job.Name)"
    @($lines) + @(Get-Content -LiteralPath "$($job.Log).err" -ErrorAction SilentlyContinue) | Out-Host
    if ($job.Process.ExitCode) { throw "$($job.Name) 失败（退出码 $($job.Process.ExitCode)），见 $($job.Log)" }
    "$($lines | Where-Object { "$_".Trim() } | Select-Object -Last 1)".Trim()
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

Push-Location $root
try {
    $vs = Find-VisualStudio
    if (-not $NoBootstrap -and -not $ToolchainOnly) { & "$PSScriptRoot\bootstrap.ps1" }
    # 上游锁定的 nightly 先装好：解决方案里两个 cargo 工程并行构建，各自让 rustup 现装会撞车。
    $channel = (Select-String -LiteralPath 'reims-vgpu\rust-toolchain.toml' -Pattern '^\s*channel\s*=\s*"([^"]+)"').Matches[0].Groups[1].Value
    if (-not ((rustup toolchain list) -match "^$([regex]::Escape($channel))-")) {
        rustup toolchain install $channel --profile minimal --component rustfmt,clippy
        if ($LASTEXITCODE) { throw "装 Rust $channel 失败" }
    }
    if ($ToolchainOnly) { return }
    $devenv = Join-Path $vs 'Common7\IDE\devenv.com'
    New-Item -ItemType Directory -Force 'artifacts\tmp' | Out-Null

    # 发布构建的 Rust 部分与 unlocker（Go）在后台与解决方案同时编，打包时再取。Rust 的另放 target\*-dist，不打乱本地
    # 增量的缓存。都在 PowerShell 里起（不经 MSBuild）：MSBuild 给子进程设的 VSTEL_MSBuildProjectFullPath、LIB 等会让
    # cc 换一种找编译器的办法，C 依赖就编得与脚本里直接调的不一样，还会来回重编。
    if ($Dist) {
        $reimsJob = if ($ReimsArtifact) {
            Start-Background 'reims' ("& '$PSScriptRoot\ci-fetch-artifact.ps1' -Name '$ReimsArtifact' " +
                "-Job 'Windows host (Reims release build)' -Out '$root\target\reims-artifact'")
        } else {
            Start-Background 'reims' "& '$PSScriptRoot\build-reims.ps1' -Dist -NoBootstrap; '$root\target\reims-dist\release'"
        }
        $hostJob = Start-Background 'vmware-host' ("Set-Location -LiteralPath '$root\host\reims-vmware-host'; " +
            "`$env:CARGO_PROFILE_RELEASE_INCREMENTAL = 'false'; " +
            "cargo build --release --locked --target-dir '$root\target\vmware-host-dist'; exit `$LASTEXITCODE")
        $utilJob = Start-Background 'reims-util' "Import-Module '$PSScriptRoot\reims-util.psm1'; Get-ReimsUtil"
        $unlockerJob = Start-Background 'unlocker' "& '$PSScriptRoot\unlocker.ps1' -Build"
    }

    # 解决方案：Detours、vmx-launcher、gpu-select、vgpu-setup、new-macos-vm、vmx-loader、vmx-shim（MSBuild 增量，/MP），
    # reims-vgpu-c 与 reims-vmware-host（cargo 增量），各工程并行。-Dist 时那两个 Rust 工程什么都不做（VGPU_BUILD_DIST，
    # 见它们的 vcxproj），由上面的后台构建编那一遍。
    $buildLog = 'artifacts\tmp\build-slnx.log'
    if ($Dist) { $env:VGPU_BUILD_DIST = '1' }
    try {
        & $devenv 'VMware-vGPU.slnx' /Build 'Release|x64' /Out $buildLog | Out-Host
        if ($LASTEXITCODE) { throw "VMware-vGPU.slnx 构建失败，见 $buildLog" }
    } finally { Remove-Item Env:VGPU_BUILD_DIST -ErrorAction SilentlyContinue }

    if ($Test) { & "$PSScriptRoot\test-reims.ps1" -Profile $TestProfile }
    if ($Test -or $SelfTest) {
        # 安装与设置程序自测（参数转义、记录协议、安装包的打包与解包核对；更新的版本比较、发布信息与清单解析、就地替换与
        # 失败倒回）。
        Invoke-Tool "$root\target\vmx-launcher\vgpu-setup.exe" @('--self-test')
        # 新建虚拟机向导自测（认 VMware 向导的那行字、版本列表、脚本的参数、重试从哪步接着做、子进程的输出与输入）。
        Invoke-Tool "$root\target\vmx-launcher\new-macos-vm.exe" @('--self-test')
    }

    $setupExe = "$root\target\vmx-launcher\vgpu-setup.exe"
    if ($Dist) {
        # 后台那份的最后一行是 reims_vgpu_c.dll 所在的目录（本机编的，或从 CI 产物解压的）
        $reimsDir = Wait-Background $reimsJob
        if (-not (Test-Path -LiteralPath "$reimsDir\reims_vgpu_c.dll")) { throw "没有 reims_vgpu_c.dll（$reimsDir）" }
        $null = Wait-Background $hostJob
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
            'target\vmx-launcher\vgpu-setup.exe'                = '.'
            'target\vmx-launcher\new-macos-vm.exe'              = '.'
            'target\vmware-host-dist\release\reims_vmx.dll'     = '.'
            'target\vmware-host-dist\release\reims-vmware-host.exe' = '.'
            'target\vmx-shim\wtsapi32.dll'                      = 'shim'
        }
        foreach ($f in $files.Keys) { Copy-Item -LiteralPath $f -Destination (Join-Path $out $files[$f]) }
        Copy-Item -LiteralPath "$reimsDir\reims_vgpu_c.dll" -Destination $out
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
        # Get-ReimsUtil 与 unlocker.ps1 -Build 的最后一行分别是 reims-util.exe 与 unlock.exe 所在布局的目录。
        $utilExe = Wait-Background $utilJob
        if (-not (Test-Path -LiteralPath $utilExe -PathType Leaf)) { throw "Get-ReimsUtil 没给出 reims-util.exe（$utilExe）" }
        Copy-Item -LiteralPath $utilExe -Destination "$out\scripts\reims-util.exe"
        $unlockerDir = Wait-Background $unlockerJob
        if (-not (Test-Path -LiteralPath "$unlockerDir\windows\unlock.exe")) { throw "unlocker.ps1 -Build 没给出 unlock.exe 的目录（$unlockerDir）" }
        Copy-Item -Recurse "$unlockerDir\windows", "$unlockerDir\iso" "$out\scripts\unlocker\"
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
        Copy-Item "$unlockerDir\LICENSE" "$out\third-party-licenses\unlocker-LICENSE"
        Copy-Item -Recurse reims-util\LICENSES "$out\third-party-licenses\reims-util-LICENSES"
        # 版本：标签构建是 vX.Y.Z，vgpu-setup 只认这种包为发布包、才更新它；别的（git describe 带提交号）不更新。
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
            # 客体包里多带了宿主包也有的文件（opencore\、vmware-setup\），会把它们换成另一份：更新程序按两份清单逐个核对
            # （upd::VerifyTree），对不上就不装，所以在这里先核对。
            foreach ($dir in $out, "$out\guest") {
                foreach ($line in Get-Content -LiteralPath "$dir\SHA256SUMS") {
                    $sha, $rel = $line -split ' [ *](?:\./)?', 2
                    if ((Get-FileHash -Algorithm SHA256 -LiteralPath "$dir\$rel").Hash -ne $sha) { throw "$dir\$rel 与 SHA256SUMS 不符" }
                }
            }
            Compress-Archive -Path $out -DestinationPath $zip
            $setupOut = Join-Path $root "artifacts\dist\VMware-vGPU-$version-setup.exe"
            Invoke-Tool $setupExe @('--make-setup', '--zip', $zip, '--out', $setupOut, '--version', $version)
            foreach ($f in $zip, $setupOut) { "打包：$f（SHA256 $((Get-FileHash -Algorithm SHA256 $f).Hash.ToLower())）" }
        }
    }

    if ($Register) { Invoke-Tool $setupExe @('--register') }
    if ($Unpark) { Invoke-Tool $setupExe @('--unpark') }
} finally {
    # 出错提前退出时，还在跑的后台构建连同它起的 cargo、go 一起停掉。
    foreach ($job in $script:background) {
        if (-not $job.Process.HasExited) { & taskkill.exe /T /F /PID $job.Process.Id *> $null }
    }
    Pop-Location
}
