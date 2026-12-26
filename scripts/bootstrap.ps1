$ErrorActionPreference = 'Stop'
# 构建要用的外部仓库，克隆到仓库根目录下（不进本仓库，见 .gitignore），并核对锁定版本。
#
# - 有我方改动的四个仓库从我们的 fork 克隆，检出 fork 分支（锁定的上游提交加上我方提交）；远端 origin 指上游、
#   fork 指我们的仓库，变基时从 origin 拉、往 fork 推。Head 是本仓库验证过的 fork 提交：新克隆检出到它（CI 可复现），
#   已有的克隆不一致只提醒，不动检出；fork 上有了新提交并验证过，就改这里的 Head。
#   reims-vgpu：上游 master fafe4af12（12-25；最新 tag nightly-2026-12-24.fbc266b 在它之前），分支 vmware-port-master。
#   metal2vulkan：reims-vgpu 的 Cargo.toml 指定的 rev aabeb86c1，分支 vmware-port（两者配套）。
#   VoodooHDA：Release368（8c7e8e2，最新的正式版；main 上之后只有 alpha），客体声卡驱动，分支 vmware-port。
#   reims-util：上游 master 056f53c，分支 vmware-port（多连接分段下载等；offline-media 直接引用它的源码）。
# - 原样使用的：Detours（宿主注入，host/vmx-common/detours.vcxproj 编它）。
#
# 已有的克隆不动，只核对锁定版本是不是当前 HEAD 的祖先。只读参考的源码（OC4VM、open-vm-tools、Mesa 的 svga 驱动、
# Linux 的 vmwgfx）不再克隆，链接见 README.md。
$repos = [ordered]@{
    'reims-vgpu'   = @{ Upstream = 'steelbrain/reims-vgpu'; Fork = 'sonyps5201314/reims-vgpu'
                        Branch = 'vmware-port-master'; Pin = 'fafe4af1268db0893e2537eb93d6d3cc0fe4dc10'
                        Head = 'b23d85233aeb2dd480f494d574310bf3fc0164bd' }
    'metal2vulkan' = @{ Upstream = 'steelbrain/metal2vulkan'; Fork = 'sonyps5201314/metal2vulkan'
                        Branch = 'vmware-port'; Pin = 'aabeb86c1ad6c94748afa1a4e8e187afa7e1bb64'
                        Head = '30e7667d8b16485dda5396e99b585394ca5d5fee' }
    'VoodooHDA'    = @{ Upstream = 'CloverHackyColor/VoodooHDA'; Fork = 'sonyps5201314/VoodooHDA'
                        Branch = 'vmware-port'; Pin = '8c7e8e2ce6de0a917be663a3192857955288c937'
                        Head = '117e40fe318347e0c2fe2fa1ddb2ec40fa0cc9f0' }
    'reims-util'   = @{ Upstream = 'steelbrain/reims-util'; Fork = 'sonyps5201314/reims-util'
                        Branch = 'vmware-port'; Pin = '056f53c8648cacf7b5b60fec3076ad23ed915659'
                        Head = 'd3fe4fdc86fc4c74df0a8ec483e58929632f0849' }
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
        if ($LASTEXITCODE) { throw "$name 与锁定版本不符，保留当前检出" }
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
