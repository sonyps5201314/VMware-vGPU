param([switch]$Darwin)
$ErrorActionPreference = 'Stop'
Push-Location (Split-Path -Parent $PSScriptRoot)
$old = @{}
foreach ($name in 'VGPU_DARWIN','TEMP','TMP','ZIG_LOCAL_CACHE_DIR','ZIG_GLOBAL_CACHE_DIR') {
    $old[$name] = [Environment]::GetEnvironmentVariable($name)
}
try {
    $env:TEMP = (New-Item -ItemType Directory -Force '.\artifacts\tmp').FullName
    $env:TMP = $env:TEMP
    $env:VGPU_DARWIN = if ($Darwin) { '1' } else { '0' }
    $env:ZIG_GLOBAL_CACHE_DIR = "$PWD\artifacts\zig-global"
    $env:ZIG_LOCAL_CACHE_DIR = "$PWD\artifacts\zig-local"
    $paths = @('target\encoder\windows\vgpu_encoder.lib')
    if ($Darwin) {
        $paths += 'target\encoder\darwin\libvgpu_encoder.a'
        if (!(Test-Path -LiteralPath 'artifacts\cross\Lib\site-packages\ziglang\zig.exe')) {
            throw '请先用 build-guest.ps1 准备交叉工具链'
        }
    }
    $start = [DateTime]::UtcNow
    & 'C:\Program Files\Microsoft Visual Studio\18\Enterprise\Common7\IDE\devenv.com' "$PWD\GuestEncoder.sln" /Rebuild "Release|x64" 2>&1 | Tee-Object -FilePath 'artifacts\vs-encoder.log'
    if ($LASTEXITCODE) { throw 'GuestEncoder 构建失败' }
    foreach ($path in $paths) {
        $lib = Get-Item -LiteralPath $path
        if ($lib.Length -eq 0 -or $lib.LastWriteTimeUtc -lt $start) { throw "缺少新构建的 $path" }
    }
} finally {
    foreach ($name in $old.Keys) { [Environment]::SetEnvironmentVariable($name, $old[$name]) }
    Pop-Location
}
