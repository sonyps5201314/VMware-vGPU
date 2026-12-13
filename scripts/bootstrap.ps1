$ErrorActionPreference = 'Stop'
$repos = [ordered]@{
    'DrDonk/OC4VM'             = 'd96aa006be696b70adaf2025e3289e52a4f1a709'
    'steelbrain/reims-vgpu'    = 'd06718de7bf23fa45668bd84c056a1ec6045c893'
    'steelbrain/reims-util'    = '92ec95fa5cb351613c4505627c5076e0163a9884'
    'steelbrain/metal2vulkan'  = 'be289d6d80ebe0f837402283ef1805ba4ab09677'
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
        if ($LASTEXITCODE -or $current -ne $rev) { throw "$name 与锁定版本不符，保留当前检出" }
        Write-Output "$name $current"
        if (!(Test-Path -LiteralPath "$name\.codegraph")) {
            Push-Location $name
            try { codegraph init } finally { Pop-Location }
        }
    }
} finally { Pop-Location }
