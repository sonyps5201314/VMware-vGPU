# 登记 / 撤销 vmx-launcher 为 vmware-vmx*.exe 的映像劫持 Debugger（写 HKLM，要管理员），连同开始菜单的显卡切换。
#   register.ps1            登记本脚本旁的 vmx-launcher.exe（发布包），没有则构建树的 target\vmx-launcher\（或 -Launcher 给的路径）
#   register.ps1 -Off       撤销：只删指向 vmx-launcher 的 Debugger 值，键里没别的值和子键才删键；删开始菜单的快捷方式
# 登记后所有 vmware-vmx 都经启动器起；启动器只对 macOS 客体起宿主，其余原样启动 vmx。
# 开始菜单（所有用户）的「VMware-vGPU 显卡切换」指向启动器旁的 gpu-select.exe：选 macOS 虚拟机用哪块 GPU。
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

# 开始菜单：快捷方式按登记时的界面语言命名，重新登记先删旧的（换了语言或位置不留两个）。
$menu = Join-Path ([Environment]::GetFolderPath('CommonPrograms')) 'VMware-vGPU'
if (Test-Path $menu) { Get-ChildItem $menu -Filter 'VMware-vGPU*.lnk' | Remove-Item }
if ($Off) {
    if ((Test-Path $menu) -and -not (Get-ChildItem $menu -Force)) { Remove-Item $menu }
    '已删开始菜单的显卡切换'
} else {
    $exe = Join-Path (Split-Path (Resolve-Path $Launcher).Path) 'gpu-select.exe'
    if (Test-Path $exe) {
        $zh = (Get-UICulture).Name -like 'zh*'
        $lnkPath = Join-Path $menu $(if ($zh) { 'VMware-vGPU 显卡切换.lnk' } else { 'VMware-vGPU GPU Selection.lnk' })
        New-Item -ItemType Directory -Force $menu | Out-Null
        $lnk = (New-Object -ComObject WScript.Shell).CreateShortcut($lnkPath)
        $lnk.TargetPath = $exe
        $lnk.WorkingDirectory = Split-Path $exe
        # 设备管理器里「显示适配器」的图标（界面窗口也用它）。
        $lnk.IconLocation = "$env:SystemRoot\System32\setupapi.dll,-1"
        $lnk.Description = if ($zh) { '选 macOS 虚拟机用哪块显卡加速' } else { 'Choose the GPU that accelerates macOS virtual machines' }
        $lnk.Save()
        "开始菜单：$lnkPath → $exe"
    } else {
        "没有 ${exe}：跳过开始菜单的显卡切换"
    }
}
