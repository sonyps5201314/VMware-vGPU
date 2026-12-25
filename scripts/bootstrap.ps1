$ErrorActionPreference = 'Stop'
# 锁定的上游版本。reims-vgpu 取 master fafe4af12（12-25，vmware-port-master 变基到它上面；最新 tag
# nightly-2026-12-24.fbc266b 在它之前），metal2vulkan 取它的 Cargo.toml 指定的 rev aabeb86c1（vmware-port 变基到它上面），
# 两者配套。VoodooHDA 取 Release368（8c7e8e2，最新的正式版；main 上之后只有 alpha），客体声卡驱动，vmware-port 分支在它上面。
# 本地分支是锁定版本加上我方提交，所以这里只核对锁定版本是不是当前 HEAD 的祖先。
$repos = [ordered]@{
    'DrDonk/OC4VM'             = 'd96aa006be696b70adaf2025e3289e52a4f1a709'
    'steelbrain/reims-vgpu'    = 'fafe4af1268db0893e2537eb93d6d3cc0fe4dc10'
    'steelbrain/reims-util'    = '056f53c8648cacf7b5b60fec3076ad23ed915659'
    'steelbrain/metal2vulkan'  = 'aabeb86c1ad6c94748afa1a4e8e187afa7e1bb64'
    'vmware/open-vm-tools'     = 'ec3aeb7d90dcbb04604110f1c7a0ee60c7061cb0'
    'CloverHackyColor/VoodooHDA' = '8c7e8e2ce6de0a917be663a3192857955288c937'
}

Push-Location (Split-Path -Parent $PSScriptRoot)
try {
    foreach ($entry in $repos.GetEnumerator()) {
        $name = $entry.Key.Split('/')[-1]
        $rev = $entry.Value
        if (-not (Test-Path -LiteralPath $name)) {
            git clone --revision=$rev --depth 1 --no-recurse-submodules "https://github.com/$($entry.Key).git" $name
            if ($LASTEXITCODE) { throw "$name 克隆失败" }
        }
        $current = git -C $name rev-parse HEAD
        if ($LASTEXITCODE) { throw "$name 无法读取当前提交" }
        # 锁定版本本身，或其上的本地移植提交（如 reims-vgpu 的 vmware-port 分支）。
        git -C $name merge-base --is-ancestor $rev HEAD
        if ($LASTEXITCODE) { throw "$name 与锁定版本不符，保留当前检出" }
        Write-Output "$name $current"
        if (!(Test-Path -LiteralPath "$name\.codegraph")) {
            Push-Location $name
            try { codegraph init } finally { Pop-Location }
        }
    }
    # 只读参考：VMware SVGA 设备协议的开源实现（显示单元、GMR/GMRFB、命令缓冲、IRQ 与 fence）。
    # 浅克隆、不预取文件内容、稀疏检出，只取相关目录，几十 MB。
    $references = [ordered]@{
        'mesa'  = @('https://gitlab.freedesktop.org/mesa/mesa.git', 'ec5742c87057b8e282168f4618d89f56b43516b8',
                    'src/gallium/drivers/svga', 'src/gallium/winsys/svga')
        'linux' = @('https://github.com/torvalds/linux.git', 'c912c0c963de8cfd561de2f7711a06eb3a623f6c',
                    'drivers/gpu/drm/vmwgfx')
    }
    foreach ($entry in $references.GetEnumerator()) {
        $name = $entry.Key
        $url, $rev, $paths = $entry.Value
        $paths = @($paths)   # 只有一个目录时多重赋值给的是字符串，展开会拆成字符
        if (-not (Test-Path -LiteralPath $name)) {
            git clone --revision=$rev --depth 1 --filter=blob:none --sparse $url $name
            if ($LASTEXITCODE) { throw "$name 克隆失败" }
            git -C $name sparse-checkout set @paths
            if ($LASTEXITCODE) { throw "$name 稀疏检出失败" }
        }
        Write-Output "$name $(git -C $name rev-parse HEAD)（参考，稀疏）"
    }
} finally { Pop-Location }
