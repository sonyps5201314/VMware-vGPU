# CI 用：等本次 run 里另一个作业上传的构建产物出现，下载解压到 -Out。scripts\build.ps1 -ReimsArtifact 在后台跑它，
# 打包作业就不必自己编 Reims（windows-reims 作业在另一台机器上编，两边不抢 4 个核）。
# 产物上传后马上就能取（upload-artifact v4 起），不用等那个作业结束；那个作业失败或被取消时立刻报错。
#
# 用法：scripts\ci-fetch-artifact.ps1 -Name <产物名> -Job <作业显示名的开头> -Out <目录> [-TimeoutMinutes 60]
# 要 GITHUB_REPOSITORY、GITHUB_RUN_ID 与 GH_TOKEN（作业要有 actions: read）。
param(
    [Parameter(Mandatory)] [string]$Name,
    [Parameter(Mandatory)] [string]$Job,
    [Parameter(Mandatory)] [string]$Out,
    [int]$TimeoutMinutes = 60
)
$ErrorActionPreference = 'Stop'
foreach ($v in 'GITHUB_REPOSITORY', 'GITHUB_RUN_ID', 'GH_TOKEN') {
    if (-not [Environment]::GetEnvironmentVariable($v)) { throw "没有环境变量 $v（只在 GitHub Actions 里用）" }
}
$run = "repos/$env:GITHUB_REPOSITORY/actions/runs/$env:GITHUB_RUN_ID"
$deadline = [DateTime]::UtcNow.AddMinutes($TimeoutMinutes)
$started = [DateTime]::UtcNow
$doneAt = $null
while ($true) {
    $artifacts = gh api "$run/artifacts?per_page=100" | ConvertFrom-Json
    if ($LASTEXITCODE) { Write-Host "查产物失败（$LASTEXITCODE），稍后再查"; Start-Sleep -Seconds 15; continue }
    $a = @($artifacts.artifacts | Where-Object { $_.name -eq $Name -and -not $_.expired }) | Select-Object -First 1
    if ($a) { break }
    $jobs = gh api "$run/jobs?per_page=100" | ConvertFrom-Json
    $j = if ($LASTEXITCODE) { $null } else { @($jobs.jobs | Where-Object { $_.name.StartsWith($Job) }) | Select-Object -First 1 }
    if ($j -and $j.status -eq 'completed') {
        # 作业结束了产物还没列出来：成功的多等一会儿（列表偶尔慢半拍），失败的直接报
        if ($j.conclusion -ne 'success') { throw "作业「$($j.name)」$($j.conclusion)，没有产物 $Name" }
        if (-not $doneAt) { $doneAt = [DateTime]::UtcNow }
        elseif (([DateTime]::UtcNow - $doneAt).TotalMinutes -gt 2) { throw "作业「$($j.name)」成功了，却没有产物 $Name" }
    }
    if ([DateTime]::UtcNow -gt $deadline) { throw "等了 $TimeoutMinutes 分钟没等到产物 $Name" }
    Start-Sleep -Seconds 15
}
Write-Host ("产物 {0}（{1:N0} 字节）在开始等后 {2:N0} 秒出现" -f $Name, $a.size_in_bytes, ([DateTime]::UtcNow - $started).TotalSeconds)
$zip = Join-Path ([IO.Path]::GetTempPath()) "$Name-$PID.zip"
# 存成文件（经 PowerShell 管道的二进制会被当成文本改坏）。API 跳转到存储的地址，跨主机时 Invoke-WebRequest 不带令牌。
Invoke-WebRequest -UseBasicParsing -OutFile $zip -Uri $a.archive_download_url `
    -Headers @{ Authorization = "Bearer $env:GH_TOKEN"; Accept = 'application/vnd.github+json' }
New-Item -ItemType Directory -Force $Out | Out-Null
Expand-Archive -LiteralPath $zip -DestinationPath $Out -Force
Remove-Item -LiteralPath $zip
Get-ChildItem -LiteralPath $Out -File | ForEach-Object { Write-Host "  $($_.Name)" }
# 最后一行：解压到的目录（build.ps1 的 Wait-Background 取它）
(Resolve-Path $Out).Path
