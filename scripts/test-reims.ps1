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
    # 上游锁定的 nightly（reims-vgpu\rust-toolchain.toml）：rustup 1.28 起不自动装，缺了就按它的写法装上
    # （CI 的测试作业直接调本脚本，不经 build.ps1）。
    $channel = (Select-String -LiteralPath 'reims-vgpu\rust-toolchain.toml' -Pattern '^\s*channel\s*=\s*"([^"]+)"').Matches[0].Groups[1].Value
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

    # 在 reims-vgpu 里跑：rust-toolchain.toml、.cargo\config.toml 与 .config\nextest.toml 都按当前目录找。
    Push-Location 'reims-vgpu'
    try {
        $common = @('--locked', '-p', $Package, '--target-dir', "$root\target\reims")
        # testkit 特性只有主包有，它的测试也都在 lib 里；reims-vgpu-c、reims-vgpu-graphics 的在 tests\ 下，全跑。
        if ($Package -eq 'reims-vgpu') { $common += @('--features', 'testkit', '--lib') }
        # 上游 settle 的这三个测试扣住一个 compute create 再等下一个，而编译池只在宿主可用内存够两个
        # （各 768 MiB，compile.rs 的 COMPUTE_MOST，按空闲内存减客体未驻留 RAM、且不超过可提交量算）时
        # 才放下一个：GitHub 的 16 GB Windows 机器上不够，就一直等到超时。本机把这个阈值调大能复现
        # 同样三个失败、同样的报错（12-26），所以 ci profile 下跳过它们，本机照跑。
        $skip = @()
        if ($Profile -eq 'ci' -and -not $Filters) {
            $skip = @('--filterset', 'not test(/^graphics::tests::settle::(a_store_after_a_reset_and_a_create_of_its_id_again_leaves_the_new_create|a_store_after_its_context_s_number_is_given_again_leaves_the_new_create|an_await_is_answered_once_its_pipeline_is_stored)$/)')
        }
        cargo nextest --version *> $null
        if ($LASTEXITCODE -eq 0) {
            # --config 给 nextest 而不是 cargo：nextest 自己跑的 cargo metadata 只认它转过去的这份。
            cargo nextest run --config $deps @common --no-fail-fast @skip @Filters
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
