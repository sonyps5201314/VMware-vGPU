$ErrorActionPreference = 'Stop'
# 构建要用的外部仓库，克隆到仓库根目录下（不进本仓库，见 .gitignore），并核对锁定版本。
#
# - 有我方改动的四个仓库从我们的 fork 克隆，检出 fork 分支（锁定的上游提交加上我方提交）；远端 origin 指上游、
#   fork 指我们的仓库，同步时从 origin 拉、往 fork 推。Head 是本仓库验证过的 fork 提交：新克隆检出到它（CI 可复现），
#   已有的克隆不一致只提醒，不动检出；fork 上有了新提交并验证过，就改这里的 Head。
#   fork 分支已公开：12-27 最后一次变基之后与上游同步一律 merge，不再改写历史。之前发布版锁定的旧提交留在
#   fork 的 tag vmware-vgpu-v0.1.0、vmware-vgpu-v0.2.0 上（克隆带全部 tag，旧版本照样能检出）。
#   reims-vgpu：上游 master 1893b4619（12-29；最新 tag nightly-2026-12-30.383581f 在它之前），分支 vmware-port-master。
#   metal2vulkan：reims-vgpu 的 Cargo.toml 指定的 rev ad56a5445，分支 vmware-port（两者配套）。
#   VoodooHDA：上游 main d9e642d（v3.7.1-alpha，起有给引导器注入的版本：IOAudioFamily 编在 kext 里，OpenCore 能注入、
#   不用批准），客体声卡驱动，分支 vmware-port（之前基于 Release368，12-27 合并上游 main）。
#   reims-util：上游 master 09b5153（nightly-2026-12-29.09b5153），分支 vmware-port（在上游之上还有：VMware 的
#     .vmdk 输出、--merge-config、给向导用的 --connections（上游固定 4 个连接）、恢复镜像有两个节点断流就换到 Apple 用的另外几家 CDN）。
# - 原样使用的：Detours（宿主注入，host/vmx-common/detours.vcxproj 编它）。
#
# 已有的克隆不动，只核对锁定版本是不是当前 HEAD 的祖先。只读参考的源码（OC4VM、open-vm-tools、Mesa 的 svga 驱动、
# Linux 的 vmwgfx）不再克隆，链接见 README.md。
$repos = [ordered]@{
    'reims-vgpu'   = @{ Upstream = 'steelbrain/reims-vgpu'; Fork = 'sonyps5201314/reims-vgpu'
                        Branch = 'vmware-port-master'; Pin = '1893b46190fa96b6d57fcea2f0beeb0733b6c38a'
                        Head = 'b918795fc2c1454a25e68f63692f07262fc91588' }
    'metal2vulkan' = @{ Upstream = 'steelbrain/metal2vulkan'; Fork = 'sonyps5201314/metal2vulkan'
                        Branch = 'vmware-port'; Pin = 'ad56a544595c967b7412cd4155b6da60d037c248'
                        Head = '25e9dad4bcb3882c84071ed4dc947bf2a0c253a8' }
    'VoodooHDA'    = @{ Upstream = 'CloverHackyColor/VoodooHDA'; Fork = 'sonyps5201314/VoodooHDA'
                        Branch = 'vmware-port'; Pin = 'd9e642d033812f2200050d5a67a940e3285bd415'
                        Head = 'e7eb2b49bae1bb0068de94a97a0ffeb33e64d8f6' }
    'reims-util'   = @{ Upstream = 'steelbrain/reims-util'; Fork = 'sonyps5201314/reims-util'
                        Branch = 'vmware-port'; Pin = '09b5153b8d358d58bf289a4e460ce1a48685c07d'
                        Head = '1209d7d49d3cbf7c50bb65fedf052fb155282958' }
    'Detours'      = @{ Upstream = 'microsoft/Detours'; Pin = '8ec477064c39a260fb6d9916c3e602168e63c0a4' }
}

Push-Location (Split-Path -Parent $PSScriptRoot)
try {
    foreach ($entry in $repos.GetEnumerator()) {
        $name = $entry.Key
        $r = $entry.Value
        if (-not (Test-Path -LiteralPath $name)) {
            if ($r.Fork) {
                # 要完整的提交历史（核对祖先、日后变基），文件内容按需取。
                git clone --filter=blob:none --no-recurse-submodules --origin fork --branch $r.Branch `
                    "https://github.com/$($r.Fork).git" $name
                if ($LASTEXITCODE) { throw "$name 克隆失败" }
                git -C $name remote add origin "https://github.com/$($r.Upstream).git"
                if ($LASTEXITCODE) { throw "$name 加上游远端失败" }
                git -C $name checkout -q -B $r.Branch $r.Head
                if ($LASTEXITCODE) { throw "$name 检出 $($r.Head) 失败（fork 上没有这个提交？）" }
            } else {
                git clone --revision=$($r.Pin) --depth 1 --no-recurse-submodules "https://github.com/$($r.Upstream).git" $name
                if ($LASTEXITCODE) { throw "$name 克隆失败" }
            }
        }
        $current = git -C $name rev-parse HEAD
        if ($LASTEXITCODE) { throw "$name 无法读取当前提交" }
        git -C $name merge-base --is-ancestor $r.Pin HEAD
        if ($LASTEXITCODE) {
            # 多半是本仓库换了锁定版本（与上游同步过），旧克隆还在之前的提交上。不替人改检出，只给出换过去的命令。
            $switch = if ($r.Fork) { "git -C $name fetch fork --tags; git -C $name checkout -B $($r.Branch) $($r.Head)" }
                      else { "git -C $name fetch --depth 1 origin $($r.Pin); git -C $name checkout $($r.Pin)" }
            throw "$name 与锁定版本不符，保留当前检出。要换到本仓库锁定的版本：$switch"
        }
        $branch = git -C $name rev-parse --abbrev-ref HEAD
        Write-Output "$name $current ($branch)"
        if ($r.Branch -and $branch -ne $r.Branch) { Write-Warning "$name 当前不在 $($r.Branch) 分支上" }
        if ($r.Head -and $current -ne $r.Head) { Write-Warning "$name 当前提交不是本仓库锁定的 $($r.Head)" }
        if ((Get-Command codegraph -ErrorAction SilentlyContinue) -and !(Test-Path -LiteralPath "$name\.codegraph")) {
            Push-Location $name
            try { codegraph init } finally { Pop-Location }
        }
    }
} finally { Pop-Location }
