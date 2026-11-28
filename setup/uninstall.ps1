# Splitwide: удаление. Возвращает обычную раскладку мониторов, снимает автозапуск, удаляет
# программу и (по желанию) виртуальные мониторы. Пакет VDD из winget остаётся:
#   winget uninstall VirtualDrivers.Virtual-Display-Driver
param([switch]$KeepVdd, [switch]$NoPause)
$ErrorActionPreference = 'Stop'

$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) {
    # В разделённом режиме окно UAC откроется на невидимом виртуальном мониторе.
    $split = (Get-ItemProperty 'HKCU:\Software\Splitwide' -ErrorAction SilentlyContinue).Split
    $uacVisible = (Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System' -ErrorAction SilentlyContinue).PromptOnSecureDesktop -eq 0
    while (-not $uacVisible -and (Get-Process splitwide -ErrorAction SilentlyContinue) -and $split -ne 0) {
        Write-Host 'Splitwide работает в разделённом режиме: окно UAC откроется на невидимом мониторе.' -ForegroundColor Yellow
        Read-Host 'Выключите разделение (Ctrl+Alt+Shift+S или клик по иконке в трее) и нажмите Enter'
        $split = (Get-ItemProperty 'HKCU:\Software\Splitwide' -ErrorAction SilentlyContinue).Split
    }
    $argList = "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`""
    if ($KeepVdd) { $argList += ' -KeepVdd' }
    if ($NoPause) { $argList += ' -NoPause' }
    Start-Process powershell -Verb RunAs -ArgumentList $argList
    exit
}

try {
    $dir = Join-Path $env:LOCALAPPDATA 'Splitwide'
    $exe = Join-Path $dir 'splitwide.exe'

    Unregister-ScheduledTask -TaskName 'Splitwide' -Confirm:$false -ErrorAction SilentlyContinue
    Get-Process splitwide -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Milliseconds 500
    if (Test-Path $exe) { Start-Process $exe '--restore' -Wait -NoNewWindow }
    Write-Host 'автозапуск снят, обычная раскладка мониторов восстановлена'

    if (-not $KeepVdd) {
        $ans = Read-Host 'Удалить и виртуальные мониторы (устройства Virtual Display Driver)? [Y/n]'
        if ($ans -notmatch '^[nNнН]') {
            Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.HardwareID -contains 'Root\MttVDD' } | ForEach-Object {
                pnputil /remove-device $_.InstanceId | Out-Null
                Write-Host "удалено устройство $($_.InstanceId)"
            }
        }
    }

    if ((Get-ItemProperty 'HKCU:\Software\Splitwide' -ErrorAction SilentlyContinue).UacChanged -eq 1) {
        Set-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System' PromptOnSecureDesktop 1 -Type DWord
        Write-Host 'защищённый рабочий стол для UAC снова включён'
    }
    Remove-Item $dir -Recurse -Force -ErrorAction SilentlyContinue
    Remove-Item 'HKCU:\Software\Splitwide' -Recurse -Force -ErrorAction SilentlyContinue
    Write-Host "`nSplitwide удалён." -ForegroundColor Green
} catch {
    Write-Host "`nОшибка: $($_.Exception.Message)" -ForegroundColor Red
}
if (-not $NoPause) { Read-Host 'Enter - закрыть' }
