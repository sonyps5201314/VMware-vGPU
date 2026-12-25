# Keep every logical CPU unparked while on AC power, so VMware's vCPU threads never queue for a core.
#
# With Windows' core parking (Balanced scheme: at least 4% of cores unparked), a few guest vCPUs
# spinning on IPIs fill the handful of unparked cores, while the vCPUs they wait for sit READY for
# 10-40 ms (one quantum) although 26+ cores are idle. Inside the guest that shows up as real-time
# threads waking late and Core Audio skipping IO cycles (evidence/2026-12-25/guest-audio/stutter.txt,
# section 9).
#
#   .\scripts\host-core-parking.ps1            # show the current settings and parking state
#   .\scripts\host-core-parking.ps1 -Unpark    # AC: min unparked cores 100% (both efficiency classes)
#   .\scripts\host-core-parking.ps1 -Restore   # AC: back to this machine's Balanced defaults (4% / 0%)
#
# Only the AC values of the active scheme change; battery (DC) settings are left alone. Needs an
# elevated shell.
param([switch]$Unpark, [switch]$Restore, [int]$Default = 4, [int]$Default1 = 0)

function Set-MinCores([int]$class0, [int]$class1) {
    powercfg /setacvalueindex SCHEME_CURRENT SUB_PROCESSOR CPMINCORES $class0
    powercfg /setacvalueindex SCHEME_CURRENT SUB_PROCESSOR CPMINCORES1 $class1
    powercfg /setactive SCHEME_CURRENT
}

function Get-AcIndex([string]$alias) {
    # The line with the AC index is localized; it is the second-to-last line, ending in 0x....
    $lines = powercfg /qh SCHEME_CURRENT SUB_PROCESSOR $alias | Where-Object { $_ -match '0x[0-9a-fA-F]{8}\s*$' }
    [Convert]::ToInt32(($lines[-2] -replace '.*0x', ''), 16)
}

if ($Unpark -and $Restore) { throw 'give -Unpark or -Restore, not both' }
if ($Unpark) { Set-MinCores 100 100 }
if ($Restore) { Set-MinCores $Default $Default1 }
if ($Unpark -or $Restore) { Start-Sleep -Seconds 2 }

"AC min unparked cores: class 0 {0}%, class 1 {1}%" -f (Get-AcIndex CPMINCORES), (Get-AcIndex CPMINCORES1)
$samples = (Get-Counter '\Processor Information(*)\Parking Status').CounterSamples |
    Where-Object { $_.InstanceName -notmatch '_Total' }
"parked now: {0} of {1} logical CPUs" -f ($samples | Where-Object CookedValue -eq 1).Count, $samples.Count
