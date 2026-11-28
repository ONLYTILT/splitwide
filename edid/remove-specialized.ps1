# Removes the EDID override created by make-specialized.ps1. Run elevated, then reboot.
param([string]$MonitorId = 'XMI3446')
Get-ChildItem "HKLM:\SYSTEM\CurrentControlSet\Enum\DISPLAY\$MonitorId" | ForEach-Object {
    $ov = Join-Path $_.PSPath 'Device Parameters\EDID_OVERRIDE'
    if (Test-Path $ov) { Remove-Item $ov -Recurse -Force; Write-Output "removed $ov" }
}
