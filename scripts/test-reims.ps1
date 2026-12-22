# 在本机跑上游 Reims（reims-vgpu）的单元测试，环境同 build-reims.ps1（本地 metal2vulkan、Ninja）。
# 用法：scripts\test-reims.ps1 [-Package reims-vgpu] [测试名过滤...]
#   例：scripts\test-reims.ps1 graphics::tests::an_ask graphics::decode::cmdbuf::tests::closed_asks
# 注意：上游用 nextest，每个测试一个进程；这里是 cargo test，全在一个进程里并发。读写进程全局状态的测试
# （trace 文件、降级计数、日志“只记一次”、gauge 等，reims-vgpu 里约 96 个）这样跑会互相干扰而失败，要单独再跑：
# 直接调测试二进制 `<exe> --exact <测试名>`，并设 CARGO_MANIFEST_DIR=reims-vgpu\crates\<包>（个别测试要它）。
[CmdletBinding(PositionalBinding = $false)]
param(
    [string]$Package = 'reims-vgpu',
    [Parameter(ValueFromRemainingArguments = $true)][string[]]$Filters
)
$ErrorActionPreference = 'Stop'
Push-Location (Split-Path -Parent $PSScriptRoot)
$old = @{}
foreach ($name in 'TEMP','TMP','Path','CMAKE_GENERATOR','CARGO_BUILD_JOBS') {
    $old[$name] = [Environment]::GetEnvironmentVariable($name)
}
try {
    $env:TEMP = (New-Item -ItemType Directory -Force '.\artifacts\tmp').FullName
    $env:TMP = $env:TEMP
    $env:Path = "C:\Program Files\Microsoft Visual Studio\18\Enterprise\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;$env:Path"
    $env:CMAKE_GENERATOR = 'Ninja'
    $env:CARGO_BUILD_JOBS = '8'
    $root = (Get-Location).Path.Replace('\','/')
    @"
[patch."https://github.com/steelbrain/metal2vulkan"]
metal2vulkan = { path = "$root/metal2vulkan/crates/metal2vulkan" }
metal2vulkan-runtime = { path = "$root/metal2vulkan/crates/metal2vulkan-runtime" }
"@ | Set-Content -Encoding utf8 'artifacts\local-deps.toml'
    $testArgs = @('--config', 'artifacts/local-deps.toml', 'test', '--locked',
        '--manifest-path', 'reims-vgpu/Cargo.toml', '-p', $Package, '--features', 'testkit',
        '--lib', '--target-dir', 'target/reims', '--')
    if ($Filters) { $testArgs += $Filters }
    cargo @testArgs
    if ($LASTEXITCODE) { throw "Reims 测试失败（$LASTEXITCODE）" }
} finally {
    foreach ($name in $old.Keys) { [Environment]::SetEnvironmentVariable($name, $old[$name]) }
    Pop-Location
}
