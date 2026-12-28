# 各脚本共用的函数。面向用户的脚本要在 Windows 自带的 Windows PowerShell 5.1 上跑（用户不必另装 PowerShell 7），
# 开发时也在 PowerShell 7 上跑。这些脚本都存成带 BOM 的 UTF-8：5.1 把不带 BOM 的脚本按系统代码页（中文系统是 GBK）读，
# 中文会乱、还可能吞掉后面的代码。
#
#   Initialize-Script   标准输出被接走时（安装程序、新建虚拟机向导捕获输出）改用 UTF-8 写；外部程序的输出按 UTF-8 读
#   Invoke-Native       运行外部程序。不用 & 的原因（5.1）：参数里的双引号不转义、空参数被丢掉；输出被接走或写了 2>$null
#                       时外部程序的标准错误变成错误记录，$ErrorActionPreference = 'Stop' 下第一行就抛错
#   Write-Utf8File      写不带 BOM 的 UTF-8（5.1 的 Set-Content -Encoding utf8 带 BOM）
#   Write-Stage         一段工作的开始：照常打一行；环境变量 VGPU_PROGRESS=1 时（向导）先多打一行给它读的标记
#   Write-Percent       进度百分比：只在 VGPU_PROGRESS=1 时打标记行

function Initialize-Script {
    if ([Console]::IsOutputRedirected) { [Console]::OutputEncoding = [Text.UTF8Encoding]::new($false) }
}

# 一个参数按 CommandLineToArgvW 的规则加引号：有空白、双引号或为空时加，引号前的反斜杠加倍、引号本身转义。
function ConvertTo-NativeArgument([string]$Argument) {
    if ($Argument.Length -gt 0 -and $Argument -notmatch '[\s"]') { return $Argument }
    $sb = [Text.StringBuilder]::new('"')
    $slashes = 0
    foreach ($c in $Argument.ToCharArray()) {
        if ($c -eq [char]'\') { $slashes++; continue }
        if ($c -eq [char]'"') { [void]$sb.Append([char]'\', 2 * $slashes + 1); $slashes = 0 }
        elseif ($slashes) { [void]$sb.Append([char]'\', $slashes); $slashes = 0 }
        [void]$sb.Append($c)
    }
    if ($slashes) { [void]$sb.Append([char]'\', 2 * $slashes) }
    [void]$sb.Append([char]'"')
    $sb.ToString()
}

# 运行外部程序，等它结束；退出码放 $LASTEXITCODE（同 &），标准输出的各行按 UTF-8 返回（给了 -OnLine 就逐行交给它）。
#   -InputText   写进标准输入后关掉（ssh 给 sudo 的密码等；不给则标准输入是空的）
#   -StdErr      标准错误：Show 打到屏幕（默认，结束后一起打）、Hide 丢掉；最近一次的标准错误另存在 $script:NativeError
#   -Check       退出码非 0 时抛错，错误里带上标准错误（没有就标准输出）的末尾几行
function Invoke-Native {
    param(
        [Parameter(Mandatory, Position = 0)] [string]$FilePath,
        [Parameter(Position = 1)] [string[]]$ArgumentList = @(),
        [string]$InputText,
        [scriptblock]$OnLine,
        [ValidateSet('Show', 'Hide')] [string]$StdErr = 'Show',
        [switch]$Check,
        [string]$WorkingDirectory
    )
    $exe = $FilePath
    if (-not [IO.Path]::IsPathRooted($exe)) {
        $cmd = Get-Command $exe -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
        if (-not $cmd) { throw "找不到程序 $FilePath" }
        $exe = $cmd.Source
    }
    $psi = New-Object Diagnostics.ProcessStartInfo $exe
    $psi.Arguments = (@($ArgumentList) | ForEach-Object { ConvertTo-NativeArgument "$_" }) -join ' '
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardInput = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $utf8 = [Text.UTF8Encoding]::new($false)
    $psi.StandardOutputEncoding = $utf8
    $psi.StandardErrorEncoding = $utf8
    if ($WorkingDirectory) { $psi.WorkingDirectory = $WorkingDirectory }
    $p = [Diagnostics.Process]::Start($psi)
    try {
        # 两个管道并行读（不会互相堵住），读到程序退出为止，不等管道关闭：VMware 界面没开时
        # vmrun start 会顺手启动一个 vmware.exe，它继承了这两个管道、一直开着，等管道关闭就永远等不到。
        # 程序退出后再把已经到达的输出读完（半秒内没有新的一行就算读完）。没读完的那次读留在后台，
        # 等那个进程退出自己结束（这里不关管道：同步管道上有读在等时关它会卡住）。
        $lines = New-Object Collections.Generic.List[string]
        $errText = New-Object Text.StringBuilder
        $outTask = $p.StandardOutput.ReadLineAsync()
        $errTask = $p.StandardError.ReadLineAsync()
        try {
            $in = New-Object IO.StreamWriter($p.StandardInput.BaseStream, $utf8)
            if ($InputText) { $in.Write($InputText) }
            $in.Close()
        } catch [IO.IOException] { }   # 程序没读完标准输入就退出了
        $quiet = $null
        while ($outTask -or $errTask) {
            $tasks = [Threading.Tasks.Task[]]@(@($outTask, $errTask) | Where-Object { $_ })
            $i = [Threading.Tasks.Task]::WaitAny($tasks, 200)
            if ($i -lt 0) {
                if (-not $p.HasExited) { continue }
                if (-not $quiet) { $quiet = [Diagnostics.Stopwatch]::StartNew() }
                elseif ($quiet.ElapsedMilliseconds -ge 500) { break }
                continue
            }
            $quiet = $null
            $t = $tasks[$i]
            $line = try { $t.Result } catch { $null }
            if ([object]::ReferenceEquals($t, $outTask)) {
                if ($null -eq $line) { $outTask = $null; continue }
                if ($OnLine) { & $OnLine $line } else { $lines.Add($line) }
                $outTask = $p.StandardOutput.ReadLineAsync()
            } else {
                if ($null -eq $line) { $errTask = $null; continue }
                [void]$errText.AppendLine($line)
                $errTask = $p.StandardError.ReadLineAsync()
            }
        }
        $p.WaitForExit()
        $err = $errText.ToString()
        $script:NativeError = $err
        $global:LASTEXITCODE = $p.ExitCode
    } finally { $p.Dispose() }
    if ($StdErr -eq 'Show' -and $err) { foreach ($l in ($err.TrimEnd() -split "`r?`n")) { Write-Host $l } }
    if ($Check -and $global:LASTEXITCODE) {
        # 错误多在标准错误里；有的程序（vmware-vdiskmanager、vmrun）写在标准输出
        $text = if ($err.Trim()) { $err } else { $lines -join "`n" }
        $tail = (($text.TrimEnd() -split "`r?`n") | Where-Object { $_.Trim() } | Select-Object -Last 5) -join ' / '
        throw "$([IO.Path]::GetFileName($exe)) 失败（退出码 $global:LASTEXITCODE）$(if ($tail) { "：$tail" })"
    }
    if (-not $OnLine) { $lines }   # 同 & 一样逐行输出：要数组时用 @(...)
}

function Write-Utf8File([string]$Path, [string]$Text) {
    [IO.File]::WriteAllText($Path, $Text, [Text.UTF8Encoding]::new($false))
}

function Write-Stage([string]$Key, [string]$Text) {
    if ($env:VGPU_PROGRESS -eq '1') { Write-Host "##vgpu stage $Key" }
    Write-Host $Text
}

function Write-Percent([double]$Value, [string]$Text = '') {
    if ($env:VGPU_PROGRESS -eq '1') { Write-Host ('##vgpu percent {0:0.0} {1}' -f $Value, $Text) }
}

Export-ModuleMember -Function Initialize-Script, ConvertTo-NativeArgument, Invoke-Native, Write-Utf8File, Write-Stage, Write-Percent
