# 找 reims-util（引导盘与离线安装盘都由它做）：发布包里它与脚本在同一目录；源码树里用 cargo 编
# reims-util 子模块（增量，没变就是空编），没有 cargo 时用已编好的。
function Get-ReimsUtil {
    $packaged = Join-Path $PSScriptRoot 'reims-util.exe'
    if (Test-Path $packaged) { return $packaged }
    $root = Split-Path -Parent $PSScriptRoot
    $exe = Join-Path $root 'target\reims-util\release\reims-util.exe'
    if (Get-Command cargo -ErrorAction SilentlyContinue) {
        cargo build --release --locked --quiet --manifest-path (Join-Path $root 'reims-util\Cargo.toml') `
            --target-dir (Join-Path $root 'target\reims-util') | Out-Host
        if ($LASTEXITCODE) { throw "reims-util 编译失败（$LASTEXITCODE）" }
    } elseif (-not (Test-Path $exe)) {
        throw '没有 reims-util：先装 Rust（https://rustup.rs），或运行 scripts\build.ps1'
    }
    $exe
}

Export-ModuleMember -Function Get-ReimsUtil
