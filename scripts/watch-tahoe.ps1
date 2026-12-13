param(
    [ValidateRange(0,1440)][int]$Minutes = 0,
    [ValidateRange(5,300)][int]$Interval = 30,
    [switch]$UntilBoot
)
$ErrorActionPreference = 'Stop'
$vm = 'F:\Virtual Machines\VMware-vGPU-Tahoe26'
$vmx = Join-Path $vm 'macos.vmx'
$log = Join-Path $vm 'vmware.log'
$vmrun = 'C:\Program Files\VMware\VMware Workstation\vmrun.exe'
$folder = New-Item -ItemType Directory -Force -Path (Join-Path (Split-Path -Parent $PSScriptRoot) 'artifacts\tahoe-first-boot')
$report = Join-Path $folder.FullName 'samples.jsonl'
$deadline = [DateTime]::UtcNow.AddMinutes($Minutes)
$initial = $null
$previous = $null
$lastGrowth = [DateTime]::UtcNow
$failures = 0
function Get-TahoeActiveDisk {
    $cfg=Get-Content -LiteralPath $vmx -Raw
    $patterns=@{
        'sata0:0.fileName'='macos(?:-[0-9]{6})?\.vmdk'
        'usb_xhci:0.fileName'='opencore(?:-[0-9]{6})?\.vmdk'
        'displayName'='VMware-vGPU-Tahoe26'
    }
    foreach($item in $patterns.GetEnumerator()){
        $pattern='(?im)^\s*'+[regex]::Escape($item.Key)+'\s*=\s*"('+ $item.Value +')"\s*(?:#.*)?$'
        $found=[regex]::Matches($cfg,$pattern)
        if($found.Count -ne 1){throw "虚拟机配置已变化 $($item.Key)"}
        if($item.Key -eq 'sata0:0.fileName'){ $name=$found[0].Groups[1].Value }
    }
    return Join-Path $vm $name
}
$disk=Get-TahoeActiveDisk
do {
    $now = [DateTime]::UtcNow
    try {
        $list = @(& $vmrun -T ws list)
        if ($LASTEXITCODE) { throw "vmrun 查询失败 $LASTEXITCODE" }
        $target = @(Get-CimInstance Win32_Process -Filter "Name='vmware-vmx.exe'" | Where-Object {
            $_.CommandLine -and $_.CommandLine.IndexOf($vmx,[StringComparison]::OrdinalIgnoreCase) -ge 0
        })
        if ($target.Count -ne 1 -or ($list -notcontains $vmx -and !(Test-Path -LiteralPath "$vmx.lck"))) {
            if ($target.Count -eq 0 -and $list -notcontains $vmx) {
                Write-Output '指定测试机没有活动进程，需检查其最后一次日志。'
                break
            }
            throw 'VMware 列表与当前进程状态暂时不一致'
        }
        $p = $target[0]
        $active=Get-TahoeActiveDisk
        if($disk -ne $active){ $previous=$null; $lastGrowth=$now; $disk=$active }
        $vmdk = Get-Item -LiteralPath $disk
        $boots = @(Select-String -LiteralPath $log -Pattern 'Guest: About to do EFI boot:' | ForEach-Object { $_.Line.Split(' ')[0] })
        $bootKey = "$($p.ProcessId)-$($boots[-1])"
        if ($null -eq $initial) { $initial = $bootKey }
        $rate = $null
        if ($previous -and $previous.id -eq $p.ProcessId) {
            $diff = $vmdk.Length - $previous.length
            if ($diff -ne 0) { $lastGrowth = $now }
            $rate = [math]::Round($diff / 1MB / ($now - $previous.utc).TotalSeconds, 2)
        }
        $previous = @{id=$p.ProcessId;length=$vmdk.Length;utc=$now}
        $record = [ordered]@{
            utc=$now.ToString('o')
            vmxPid=$p.ProcessId
            vmrunListed=($list -contains $vmx)
            activeDisk=$vmdk.Name
            bootCount=$boots.Count
            lastEfi=$boots[-1]
            diskMiB=[math]::Round($vmdk.Length/1MB,2)
            growthMiBs=$rate
            unchangedSeconds=[int]($now-$lastGrowth).TotalSeconds
            vmxReadMiB=[math]::Round($p.ReadTransferCount/1MB,2)
            vmxWriteMiB=[math]::Round($p.WriteTransferCount/1MB,2)
            cpuSeconds=[math]::Round(($p.UserModeTime+$p.KernelModeTime)/1e7,2)
            freeGiB=[math]::Round((Get-PSDrive F).Free/1GB,2)
        }
        $line = $record | ConvertTo-Json -Compress
        Add-Content -LiteralPath $report -Value $line -Encoding utf8
        Write-Output $line
        $failures = 0
        if ($UntilBoot -and $initial -ne $bootKey) { Write-Output '检测到新的引导阶段。'; break }
        if ($record.freeGiB -lt 12) { Write-Warning '宿主剩余空间不足 12 GiB，请检查。'; break }
    } catch {
        $failures++
        if ($failures -ge 3) { throw }
        Write-Warning $_
    }
    if ($Minutes -eq 0 -and $failures -eq 0) { break }
    Start-Sleep -Seconds $Interval
} while ([DateTime]::UtcNow -lt $deadline -or $failures -gt 0)
