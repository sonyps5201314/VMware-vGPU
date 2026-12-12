$ErrorActionPreference = 'Stop'
Push-Location (Split-Path -Parent $PSScriptRoot)
$old = @{}
foreach ($name in 'TEMP','TMP','Path','CMAKE_GENERATOR','CARGO_BUILD_JOBS','CARGO_PROFILE_RELEASE_LTO','CARGO_PROFILE_RELEASE_DEBUG') {
    $old[$name] = [Environment]::GetEnvironmentVariable($name)
}
try {
    & "$PSScriptRoot\bootstrap.ps1"
    $env:TEMP = (New-Item -ItemType Directory -Force '.\artifacts\tmp').FullName
    $env:TMP = $env:TEMP
    $env:Path = "C:\Program Files\Microsoft Visual Studio\18\Enterprise\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;$env:Path"
    $env:CMAKE_GENERATOR = 'Ninja'
    $env:CARGO_BUILD_JOBS = '8'
    $env:CARGO_PROFILE_RELEASE_LTO = 'false'
    $env:CARGO_PROFILE_RELEASE_DEBUG = '0'
    $root = (Get-Location).Path.Replace('\','/')
    @"
[patch."https://github.com/steelbrain/metal2vulkan"]
metal2vulkan = { path = "$root/metal2vulkan/crates/metal2vulkan" }
metal2vulkan-runtime = { path = "$root/metal2vulkan/crates/metal2vulkan-runtime" }
"@ | Set-Content -Encoding utf8 'artifacts\local-deps.toml'
    cargo --config artifacts/local-deps.toml build --release --locked --manifest-path reims-vgpu/Cargo.toml -p reims-vgpu-c --target-dir target/reims
    if ($LASTEXITCODE) { throw "上游 Reims 宿主库构建失败" }
    Get-FileHash -LiteralPath 'target\reims\release\reims_vgpu_c.dll'
} finally {
    foreach ($name in $old.Keys) { [Environment]::SetEnvironmentVariable($name, $old[$name]) }
    Pop-Location
}
