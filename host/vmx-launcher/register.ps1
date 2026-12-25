# 登记 / 撤销 vmx-launcher 为 vmware-vmx*.exe 的映像劫持 Debugger（写 HKLM，要管理员）。
#   register.ps1            登记本脚本旁的 vmx-launcher.exe（发布包），没有则构建树的 target\vmx-launcher\（或 -Launcher 给的路径）
#   register.ps1 -Off       撤销：只删指向 vmx-launcher 的 Debugger 值，键里没别的值和子键才删键
# 登记后所有 vmware-vmx 都经启动器起；启动器只对 macOS 客体起宿主，其余原样启动 vmx。
param(
    [switch]$Off,
    [string]$Launcher
)
if (-not $Launcher) {
    # 发布包里与启动器平铺在一个目录；仓库里指向构建树。
    $Launcher = Join-Path $PSScriptRoot 'vmx-launcher.exe'
    if (-not (Test-Path $Launcher)) { $Launcher = Join-Path $PSScriptRoot '..\..\target\vmx-launcher\vmx-launcher.exe' }
}
$ErrorActionPreference = 'Stop'
$base = 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Image File Execution Options'
foreach ($name in 'vmware-vmx.exe', 'vmware-vmx-debug.exe', 'vmware-vmx-stats.exe') {
    $key = Join-Path $base $name
    if ($Off) {
        if (-not (Test-Path $key)) { continue }
        $value = (Get-ItemProperty $key -Name Debugger -ErrorAction SilentlyContinue).Debugger
        if ($value -and $value -like '*vmx-launcher.exe*') {
            Remove-ItemProperty $key -Name Debugger
            $item = Get-Item $key
            if ($item.ValueCount -eq 0 -and $item.SubKeyCount -eq 0) { Remove-Item $key }
            "已撤销 $name"
        } elseif ($value) {
            "跳过 ${name}：Debugger 不是 vmx-launcher（$value）"
        }
    } else {
        $path = (Resolve-Path $Launcher).Path
        New-Item $key -Force | Out-Null
        New-ItemProperty $key -Name Debugger -Value "`"$path`"" -PropertyType String -Force | Out-Null
        "已登记 $name → $path"
    }
}
