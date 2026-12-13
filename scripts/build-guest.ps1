param([switch]$Finder,[switch]$Display,[switch]$Ssh)
$ErrorActionPreference = 'Stop'
Push-Location (Split-Path -Parent $PSScriptRoot)
$old = @{}
foreach ($name in 'TEMP','TMP','Path','MACOSX_DEPLOYMENT_TARGET','ZIG_LOCAL_CACHE_DIR','ZIG_GLOBAL_CACHE_DIR') {
    $old[$name] = [Environment]::GetEnvironmentVariable($name)
}
try {
    & "$PSScriptRoot\bootstrap.ps1"
    $env:TEMP = (New-Item -ItemType Directory -Force '.\artifacts\tmp').FullName
    $env:TMP = $env:TEMP
    if (-not (Test-Path -LiteralPath 'artifacts\cross\Scripts\python.exe')) {
        python -m venv artifacts\cross
        if ($LASTEXITCODE) { throw '无法创建本地 Python 环境' }
    }
    $python = Join-Path $PWD 'artifacts\cross\Scripts\python.exe'
    & $python -m pip install --disable-pip-version-check --only-binary=:all: cargo-zigbuild==0.24.1 ziglang==0.15.2 pycdlib==1.14.0
    if ($LASTEXITCODE) { throw '交叉工具安装失败' }
    rustup target add x86_64-apple-darwin x86_64-unknown-uefi --toolchain stable
    if ($LASTEXITCODE) { throw 'Rust 目标不可用' }
    $env:Path = "$PWD\artifacts\cross\Scripts;$PWD\artifacts\cross\Lib\site-packages\ziglang;$env:Path"
    $env:ZIG_GLOBAL_CACHE_DIR = "$PWD\artifacts\zig-global"
    $env:ZIG_LOCAL_CACHE_DIR = "$PWD\artifacts\zig-local"
    $env:MACOSX_DEPLOYMENT_TARGET = '13.0'
    & "$PSScriptRoot\build-encoder.ps1" -Darwin
    $crossTarget = if ($Ssh) { 'target/ssh-guest' } elseif ($Display) { 'target/display' } else { 'target/guest' }
    cargo +stable zigbuild --manifest-path guest-macos/Cargo.toml --target-dir $crossTarget --target x86_64-apple-darwin --locked --release
    if ($LASTEXITCODE) { throw 'macOS 客户端交叉编译失败' }
    cargo +stable build --manifest-path guest-macos/Cargo.toml --target-dir target/guest --locked --release
    if ($LASTEXITCODE) { throw '本机对照程序编译失败' }
    cargo +stable build --manifest-path guest-probe/Cargo.toml --target-dir target/efi --target x86_64-unknown-uefi --locked --release
    if ($LASTEXITCODE) { throw 'UEFI 探针编译失败' }
    if ($Ssh) {
        if (!(Test-Path -LiteralPath 'artifacts\ssh-env\Scripts\python.exe')) {
            python -m venv artifacts\ssh-env
            if ($LASTEXITCODE) { throw '无法创建本地 SSH 环境' }
        }
        & '.\artifacts\ssh-env\Scripts\python.exe' -m pip install --disable-pip-version-check --only-binary=:all: paramiko==5.1.0 pycdlib==1.14.0
        if ($LASTEXITCODE) { throw 'SSH 依赖安装失败' }
    } elseif ($Finder -or $Display) {
        $addresses = @(Get-NetIPAddress -InterfaceAlias 'VMware Network Adapter VMnet8' -AddressFamily IPv4 | Select-Object -ExpandProperty IPAddress)
        if ($addresses.Count -ne 1) { throw '无法唯一确定 VMnet8 宿主地址' }
        $options = @()
        if ($Display) { $options += '--display' }
        & $python -X utf8 scripts\finder_iso.py "$($addresses[0]):43726" @options
    } else {
        & $python -X utf8 scripts\guest_iso.py
    }
    if ($LASTEXITCODE) { throw '客体介质生成或回读失败' }
} finally {
    foreach ($name in $old.Keys) {
        if ($null -eq $old[$name]) { Remove-Item -LiteralPath "Env:$name" -ErrorAction SilentlyContinue }
        else { [Environment]::SetEnvironmentVariable($name, $old[$name]) }
    }
    Pop-Location
}
