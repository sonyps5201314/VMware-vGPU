$ErrorActionPreference = 'Stop'
# 锁定的上游版本。reims-vgpu 取 master 517d9e8e5（12-21；nightly-2026-12-17.85d71eb 之后上游再没出
# nightly，最新 master 实测可用，见 evidence/2026-12-22/perf/vertex-fetch-master.txt），
# metal2vulkan 取它的 Cargo.toml 指定的 rev，两者配套。
$repos = [ordered]@{
    'DrDonk/OC4VM'             = 'd96aa006be696b70adaf2025e3289e52a4f1a709'
    'steelbrain/reims-vgpu'    = '517d9e8e56a83df23d175721921da22fe99fcc5f'
    'steelbrain/reims-util'    = '056f53c8648cacf7b5b60fec3076ad23ed915659'
    'steelbrain/metal2vulkan'  = '1cffdd898d970ef5c24e128ac90ac377e768f903'
    'vmware/open-vm-tools'     = 'ec3aeb7d90dcbb04604110f1c7a0ee60c7061cb0'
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
} finally { Pop-Location }
