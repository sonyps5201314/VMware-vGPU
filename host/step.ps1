# 桌面启动器 "VMware-vGPU 下一步.cmd" 运行的当前步骤。每一步只改这里的 $Step，桌面文件不变。
# 需要管理员权限，非管理员启动时自动通过 UAC 重新以管理员运行。
# 窗口输出同时写入 artifacts/desktop-step.log；各步骤自己的证据写在 evidence/ 下。

$Step = 'host\smoke_guest_ram.py'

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
[Console]::OutputEncoding = [Text.Encoding]::UTF8
"[$(Get-Date -Format s)] $Step" | Set-Content $Log -Encoding utf8
python $Step 2>&1 | Tee-Object -FilePath $Log -Append
"exit=$LASTEXITCODE" | Tee-Object -FilePath $Log -Append
Read-Host '完成，按回车关闭'
