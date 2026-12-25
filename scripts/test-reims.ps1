# 在本机跑上游 Reims（reims-vgpu）的单元测试，环境同 build-reims.ps1（上游锁定的 nightly、本地 metal2vulkan、Ninja）。
# 用法：scripts\test-reims.ps1 [-Package reims-vgpu] [-Profile default] [nextest 的过滤参数...]
#   例：scripts\test-reims.ps1 graphics::tests::an_ask graphics::decode::cmdbuf::tests::closed_asks
#   例：scripts\test-reims.ps1 -Profile ci           # 上游 CI 的配置（跳过要 GPU 的测试）
# 跟上游一样用 cargo-nextest：每个测试一个进程，读写进程全局状态的测试（trace 文件、降级计数、日志“只记一次”、
# gauge 等）不再互相干扰。没装 nextest 时退回 cargo test（这些测试会失败，要单独再跑）。
[CmdletBinding(PositionalBinding = $false)]
param(
    [string]$Package = 'reims-vgpu',
    [string]$Profile = 'default',
    [Parameter(ValueFromRemainingArguments = $true)][string[]]$Filters
)
$ErrorActionPreference = 'Stop'
Push-Location (Split-Path -Parent $PSScriptRoot)
$old = @{}
foreach ($name in 'TEMP','TMP','Path','CMAKE_GENERATOR','CARGO_BUILD_JOBS','NEXTEST_PROFILE') {
    $old[$name] = [Environment]::GetEnvironmentVariable($name)
}
try {
    $root = (Get-Location).Path
    $env:TEMP = (New-Item -ItemType Directory -Force '.\artifacts\tmp').FullName
    $env:TMP = $env:TEMP
    $vs = $env:VSINSTALLDIR
    if (-not $vs) {
        $vs = & "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * `
            -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    }
    $env:Path = "$(Join-Path $vs 'Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja');$env:Path"
    $env:CMAKE_GENERATOR = 'Ninja'
    $env:CARGO_BUILD_JOBS = $null
    $env:NEXTEST_PROFILE = $Profile
    $deps = "$root\artifacts\local-deps.toml"
    $m2v = ($root -replace '\\', '/') + '/metal2vulkan/crates'
    @"
[patch."https://github.com/steelbrain/metal2vulkan"]
metal2vulkan = { path = "$m2v/metal2vulkan" }
metal2vulkan-runtime = { path = "$m2v/metal2vulkan-runtime" }
"@ | Set-Content -Encoding utf8 $deps

    # 在 reims-vgpu 里跑：rust-toolchain.toml、.cargo\config.toml 与 .config\nextest.toml 都按当前目录找。
    Push-Location 'reims-vgpu'
    try {
        $common = @('--locked', '-p', $Package, '--features', 'testkit', '--lib', '--target-dir', "$root\target\reims")
        cargo nextest --version *> $null
        if ($LASTEXITCODE -eq 0) {
            # --config 给 nextest 而不是 cargo：nextest 自己跑的 cargo metadata 只认它转过去的这份。
            cargo nextest run --config $deps @common --no-fail-fast @Filters
        } else {
            Write-Warning '没装 cargo-nextest（cargo install cargo-nextest --locked），退回 cargo test：全在一个进程里并发'
            cargo --config $deps test @common -- @Filters
        }
        if ($LASTEXITCODE) { throw "Reims 测试失败（$LASTEXITCODE）" }
    } finally { Pop-Location }
} finally {
    # 原来没有的变量要删掉：[Environment]::SetEnvironmentVariable 收到 PowerShell 的 $null 会变成空串留下来。
    foreach ($name in $old.Keys) {
        if ($null -eq $old[$name]) { Remove-Item "Env:$name" -ErrorAction SilentlyContinue }
        else { Set-Item "Env:$name" $old[$name] }
    }
    Pop-Location
}
