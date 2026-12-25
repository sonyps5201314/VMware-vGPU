param(
    # 发布构建：用上游 [profile.release] 原样（thin LTO、line-tables-only），不开增量，产物放 target\reims-dist。
    [switch]$Dist,
    # 不跑 bootstrap.ps1（VS 解决方案里的工程用：一键脚本已先跑过）。
    [switch]$NoBootstrap
)
$ErrorActionPreference = 'Stop'
Push-Location (Split-Path -Parent $PSScriptRoot)
$old = @{}
foreach ($name in 'TEMP','TMP','Path','CMAKE_GENERATOR','CARGO_BUILD_JOBS','CARGO_INCREMENTAL',
                  'CARGO_PROFILE_RELEASE_LTO','CARGO_PROFILE_RELEASE_DEBUG','CARGO_PROFILE_RELEASE_INCREMENTAL') {
    $old[$name] = [Environment]::GetEnvironmentVariable($name)
}
try {
    if (-not $NoBootstrap) { & "$PSScriptRoot\bootstrap.ps1" }
    $root = (Get-Location).Path
    $env:TEMP = (New-Item -ItemType Directory -Force '.\artifacts\tmp').FullName
    $env:TMP = $env:TEMP
    # 依赖里有 CMake 构建的 crate：用 VS 自带的 Ninja（VS 里构建时有 VSINSTALLDIR，否则用 vswhere 找）。
    $vs = $env:VSINSTALLDIR
    if (-not $vs) {
        $vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * `
            -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    }
    $env:Path = "$(Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja');$env:Path"
    $env:CMAKE_GENERATOR = 'Ninja'
    $env:CARGO_BUILD_JOBS = $null
    $env:CARGO_INCREMENTAL = $null
    if ($Dist) {
        $targetDir = "$root\target\reims-dist"
        $env:CARGO_PROFILE_RELEASE_LTO = $null
        $env:CARGO_PROFILE_RELEASE_DEBUG = $null
        $env:CARGO_PROFILE_RELEASE_INCREMENTAL = 'false'
    } else {
        # 本地迭代：关 LTO、不要调试信息、开增量，改一处只重编受影响的 crate 与 CGU。
        $targetDir = "$root\target\reims"
        $env:CARGO_PROFILE_RELEASE_LTO = 'false'
        $env:CARGO_PROFILE_RELEASE_DEBUG = '0'
        $env:CARGO_PROFILE_RELEASE_INCREMENTAL = 'true'
    }

    # 上游锁定的 nightly（reims-vgpu\rust-toolchain.toml）：rustup 1.28 起不自动装，缺了就按它的写法装上。
    $channel = (Select-String -LiteralPath 'reims-vgpu\rust-toolchain.toml' -Pattern '^\s*channel\s*=\s*"([^"]+)"').Matches[0].Groups[1].Value
    $hostChannel = (Select-String -LiteralPath 'host\reims-vmware-host\rust-toolchain.toml' -Pattern '^\s*channel\s*=\s*"([^"]+)"').Matches[0].Groups[1].Value
    if ($hostChannel -ne $channel) {
        Write-Warning "host\reims-vmware-host\rust-toolchain.toml 用 $hostChannel，上游 Reims 已是 $channel：同步上游后跟着改"
    }
    if (-not ((rustup toolchain list) -match "^$([regex]::Escape($channel))-")) {
        rustup toolchain install $channel --profile minimal --component rustfmt,clippy
        if ($LASTEXITCODE) { throw "装 Rust $channel 失败" }
    }

    $deps = "$root\artifacts\local-deps.toml"
    $m2v = ($root -replace '\\', '/') + '/metal2vulkan/crates'
    @"
[patch."https://github.com/steelbrain/metal2vulkan"]
metal2vulkan = { path = "$m2v/metal2vulkan" }
metal2vulkan-runtime = { path = "$m2v/metal2vulkan-runtime" }
"@ | Set-Content -Encoding utf8 $deps

    # 在 reims-vgpu 里跑：rust-toolchain.toml 与 .cargo\config.toml（-Zthreads=0）都按当前目录找。
    Push-Location 'reims-vgpu'
    try {
        cargo --config $deps build --release --locked -p reims-vgpu-c --target-dir $targetDir
        if ($LASTEXITCODE) { throw "上游 Reims 宿主库构建失败" }
    } finally { Pop-Location }
    Get-FileHash -LiteralPath "$targetDir\release\reims_vgpu_c.dll"
} finally {
    # 原来没有的变量要删掉：[Environment]::SetEnvironmentVariable 收到 PowerShell 的 $null 会变成空串留下来。
    foreach ($name in $old.Keys) {
        if ($null -eq $old[$name]) { Remove-Item "Env:$name" -ErrorAction SilentlyContinue }
        else { Set-Item "Env:$name" $old[$name] }
    }
    Pop-Location
}
