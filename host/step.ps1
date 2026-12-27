# 桌面启动器 "VMware-vGPU 下一步.cmd" 运行的当前步骤。每一步只改这里的 $Step，桌面文件不变。
# 需要管理员权限，非管理员启动时自动通过 UAC 重新以管理员运行。
# 窗口输出同时写入 artifacts/desktop-step.log；各步骤自己的证据写在 evidence/ 下。
# $Step 为 .py 时用 python 运行；否则为可执行文件（相对项目根），宿主库 DLL 已在 PATH 中。

$Step = 'target\vmware-host\release\reims-vmware-host.exe'
# --headless：不开宿主窗口，画面只在 VMware 窗口里，显示器的模式跟着 VMware 控制台视图的大小。
# --stay：常驻，虚拟机没开机就等它开机，关机后等下一次；客体只在开机时有宿主才接管 SVGA，
# 所以先开这个窗口再开机（或重启客体），VMware 窗口就显示加速的桌面。
# 登记了映像劫持（target\vmx-launcher\vgpu-setup.exe --register）时不必再开这个窗口：macOS 虚拟机开机时启动器自动起宿主、
# 关机随之结束。两者同时在也只有一个服务（宿主按 vmx 进程号互斥），这里的只等着。
$StepArgs = @('--headless', '--stay')

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) {
    Start-Process pwsh -Verb RunAs -ArgumentList '-NoProfile', '-ExecutionPolicy', 'Bypass', '-File', "`"$PSCommandPath`""
    exit
}

$Root = Split-Path $PSScriptRoot
Set-Location $Root
$Log = Join-Path $Root 'artifacts\desktop-step.log'
$env:PYTHONIOENCODING = 'utf-8'
$env:PATH = "$Root\target\reims\release;$env:PATH"
[Console]::OutputEncoding = [Text.Encoding]::UTF8
"[$(Get-Date -Format s)] $Step $StepArgs" | Set-Content $Log -Encoding utf8
if ($Step -like '*.py') {
    python $Step @StepArgs 2>&1 | Tee-Object -FilePath $Log -Append
} else {
    & (Join-Path $Root $Step) @StepArgs 2>&1 | Tee-Object -FilePath $Log -Append
}
"exit=$LASTEXITCODE" | Tee-Object -FilePath $Log -Append
Read-Host '完成，按回车关闭'
