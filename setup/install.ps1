# Splitwide: установка в один шаг.
#  1. ставит Virtual Display Driver через winget (если его нет)
#  2. копирует splitwide.exe в C:\Program Files\Splitwide и подписывает его (см. Install-Signature)
#  3. splitwide.exe --setup: выбирает монитор (ультраширокий, иначе основной), пишет config.ini и vdd_settings.xml
#  4. создаёт два виртуальных монитора (два устройства Root\MttVDD по одному монитору)
#  5. регистрирует автозапуск (задача планировщика "Splitwide") и запускает программу
# Повторный запуск безопасен: обновляет exe, существующие config.ini и устройства не трогает.
# Настройки и лог: %LOCALAPPDATA%\Splitwide.
param([switch]$NoPause)
$ErrorActionPreference = 'Stop'

# ---- права администратора
$admin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
if (-not $admin) {
    # В разделённом режиме основной монитор виртуальный, и окно UAC (защищённый рабочий стол,
    # его компоновщик не видит) откроется на невидимом экране.
    $split = (Get-ItemProperty 'HKCU:\Software\Splitwide' -ErrorAction SilentlyContinue).Split
    $uacVisible = (Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System' -ErrorAction SilentlyContinue).PromptOnSecureDesktop -eq 0
    while (-not $uacVisible -and (Get-Process splitwide -ErrorAction SilentlyContinue) -and $split -ne 0) {
        Write-Host 'Splitwide работает в разделённом режиме: окно UAC откроется на невидимом мониторе.' -ForegroundColor Yellow
        Read-Host 'Выключите разделение (Ctrl+Alt+Shift+S или клик по иконке в трее) и нажмите Enter'
        $split = (Get-ItemProperty 'HKCU:\Software\Splitwide' -ErrorAction SilentlyContinue).Split
    }
    $argList = "-NoProfile -ExecutionPolicy Bypass -File `"$PSCommandPath`""
    if ($NoPause) { $argList += ' -NoPause' }
    Start-Process powershell -Verb RunAs -ArgumentList $argList
    exit
}

function Step($text) { Write-Host "`n== $text" -ForegroundColor Cyan }
function Fail($text) { throw $text }

function Invoke-Splitwide($exe, $arg) {
    # without -NoNewWindow: a uiAccess exe has to be started through ShellExecute
    $p = Start-Process $exe $arg -Wait -PassThru -WindowStyle Hidden
    return $p.ExitCode
}

# splitwide.exe has uiAccess="true" in its manifest, so its overlay can stay above Task View
# (Win+Tab). Windows only starts such an exe from a secure folder and signed by a trusted
# certificate. We make a self-signed one, trust it, sign the exe and delete the private key right
# away, so nothing else can ever be signed with it. Reinstalling replaces the old certificate.
$CertSubject = 'CN=Splitwide local code signing'
function Install-Signature($exe) {
    # -DeleteKey only binds with an explicit Cert:\ path, not through the pipeline
    foreach ($store in 'My', 'Root', 'TrustedPublisher') {
        foreach ($c in @(Get-ChildItem "Cert:\LocalMachine\$store" | Where-Object Subject -eq $CertSubject)) {
            $path = "Cert:\LocalMachine\$store\$($c.Thumbprint)"
            if ($store -eq 'My') { Remove-Item -Path $path -DeleteKey } else { Remove-Item -Path $path }
        }
    }
    $cert = New-SelfSignedCertificate -Type CodeSigningCert -Subject $CertSubject -CertStoreLocation Cert:\LocalMachine\My `
                -NotAfter (Get-Date).AddYears(20) -KeyExportPolicy NonExportable
    $cer = Join-Path $env:TEMP "splitwide-$($cert.Thumbprint).cer"
    try {
        Export-Certificate -Cert $cert -FilePath $cer | Out-Null
        Import-Certificate -FilePath $cer -CertStoreLocation Cert:\LocalMachine\Root | Out-Null
        Import-Certificate -FilePath $cer -CertStoreLocation Cert:\LocalMachine\TrustedPublisher | Out-Null
        $sig = Set-AuthenticodeSignature -FilePath $exe -Certificate $cert -HashAlgorithm SHA256
    } finally {
        Remove-Item $cer -ErrorAction SilentlyContinue
        Remove-Item -Path "Cert:\LocalMachine\My\$($cert.Thumbprint)" -DeleteKey  # the private key is gone
    }
    if ($sig.Status -ne 'Valid') { Fail "не удалось подписать splitwide.exe: $($sig.StatusMessage)" }
    Write-Host "подписан сертификатом $($cert.Thumbprint), закрытый ключ удалён"
}

function Get-VddDevices {
    @(Get-PnpDevice -ErrorAction SilentlyContinue | Where-Object { $_.HardwareID -contains 'Root\MttVDD' })
}

try {
    $root = Split-Path -Parent $PSScriptRoot
    $dir  = Join-Path $env:ProgramFiles 'Splitwide'
    $exe  = Join-Path $dir 'splitwide.exe'
    $data = Join-Path $env:LOCALAPPDATA 'Splitwide'
    $task = 'Splitwide'

    # ---- 1. splitwide.exe: из архива релиза или из сборки
    Step 'splitwide.exe'
    $src = @("$root\splitwide.exe", "$root\splitwide\build\splitwide.exe") | Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $src) {
        Write-Host 'готового exe нет, собираю (нужны VS 2022 Build Tools и CMake)'
        & cmd /c "`"$root\splitwide\build.cmd`""
        if ($LASTEXITCODE -ne 0) { Fail 'сборка не удалась' }
        $src = "$root\splitwide\build\splitwide.exe"
    }
    Write-Host $src

    # ---- 2. Virtual Display Driver
    Step 'Virtual Display Driver'
    $pkgRoot = Join-Path $env:LOCALAPPDATA 'Microsoft\WinGet\Packages'
    $findPkg = { Get-ChildItem $pkgRoot -Directory -Filter 'VirtualDrivers.Virtual-Display-Driver*' -ErrorAction SilentlyContinue | Select-Object -First 1 }
    $pkg = & $findPkg
    if (-not $pkg) {
        if (-not (Get-Command winget -ErrorAction SilentlyContinue)) { Fail 'нет winget: установите "App Installer" из Microsoft Store' }
        winget install --id VirtualDrivers.Virtual-Display-Driver -e --silent --accept-package-agreements --accept-source-agreements
        $pkg = & $findPkg
        if (-not $pkg) { Fail 'winget не установил Virtual Display Driver' }
    }
    $arch   = if ($env:PROCESSOR_ARCHITECTURE -eq 'ARM64') { 'ARM64' } else { 'x86' }  # папка x86 содержит amd64-драйвер
    $inf    = Join-Path $pkg.FullName "SignedDrivers\$arch\VDD\MttVDD.inf"
    $devcon = Join-Path $pkg.FullName 'Dependencies\devcon.exe'
    foreach ($f in $inf, $devcon) { if (-not (Test-Path $f)) { Fail "не найден $f" } }
    Write-Host $pkg.FullName

    # ---- 3. копия программы
    Step "установка в $dir"
    Get-ScheduledTask -TaskName $task -ErrorAction SilentlyContinue | Stop-ScheduledTask -ErrorAction SilentlyContinue
    Get-Process splitwide -ErrorAction SilentlyContinue | Stop-Process -Force
    Start-Sleep -Milliseconds 500
    New-Item -ItemType Directory -Force $dir, $data | Out-Null
    Copy-Item $src $exe -Force
    Install-Signature $exe
    Remove-Item (Join-Path $data 'splitwide.exe') -ErrorAction SilentlyContinue  # copy from versions <= 0.2.1

    # ---- 4. монитор + настройки драйвера
    Step 'поиск монитора'
    $r = Invoke-Splitwide $exe '--setup'
    if ($r -eq 3) { Fail 'не найден ни один монитор для разделения' }
    if ($r -ne 0) { Fail "splitwide.exe --setup завершился с кодом $r" }

    # ---- 5. два виртуальных монитора
    Step 'виртуальные мониторы'
    $have = (Get-VddDevices).Count
    if ($have -gt 2) { Write-Host "внимание: устройств Root\MttVDD $have, нужно 2 (лишние можно удалить в диспетчере устройств)" -ForegroundColor Yellow }
    for ($i = $have; $i -lt 2; $i++) {
        Write-Host "создаю виртуальный монитор $($i + 1) из 2 (Windows может спросить, доверять ли драйверу)"
        & $devcon install $inf 'Root\MttVDD' | Out-Host
        if ($LASTEXITCODE -gt 1) { Fail "devcon install завершился с кодом $LASTEXITCODE" }  # 1 = нужна перезагрузка
    }
    if ($have -lt 2) {
        Start-Sleep -Seconds 2
        $r = Invoke-Splitwide $exe '--setup'  # перезапуск всех экземпляров, чтобы новые прочитали настройки
        if ($r -ne 0) { Fail "splitwide.exe --setup завершился с кодом $r" }
    }
    Write-Host "устройств Root\MttVDD: $((Get-VddDevices).Count)"

    # ---- 6. автозапуск
    Step 'автозапуск'
    $user      = "$env:USERDOMAIN\$env:USERNAME"
    # Task Scheduler starts programs with CreateProcess, which refuses uiAccess exes
    # (ERROR_ELEVATION_REQUIRED); ShellExecute (here via rundll32, no console window) works.
    $action    = New-ScheduledTaskAction -Execute "$env:SystemRoot\System32\rundll32.exe" `
                     -Argument "shell32.dll,ShellExec_RunDLL `"$exe`""
    $trigger   = New-ScheduledTaskTrigger -AtLogOn -User $user
    $principal = New-ScheduledTaskPrincipal -UserId $user -LogonType Interactive -RunLevel Highest  # чтобы двигать и окна администратора
    $settings  = New-ScheduledTaskSettingsSet -ExecutionTimeLimit ([TimeSpan]::Zero) -AllowStartIfOnBatteries `
                     -DontStopIfGoingOnBatteries -MultipleInstances IgnoreNew -Priority 4 `
                     -RestartCount 3 -RestartInterval (New-TimeSpan -Minutes 1)
    Register-ScheduledTask -TaskName $task -Action $action -Trigger $trigger -Principal $principal -Settings $settings -Force | Out-Null
    Start-ScheduledTask -TaskName $task

    Write-Host "`nГотово. Splitwide запущен (иконка в трее)." -ForegroundColor Green
    Write-Host '  клик по иконке или Ctrl+Alt+Shift+S - включить/выключить разделение'
    Write-Host '  правый клик - пресеты и настройки,  Ctrl+Alt+Shift+Q - выход'
} catch {
    Write-Host "`nОшибка: $($_.Exception.Message)" -ForegroundColor Red
    # don't leave the desktop on invisible virtual monitors: bring back whatever was installed
    Start-ScheduledTask -TaskName 'Splitwide' -ErrorAction SilentlyContinue
    if (-not $NoPause) { Read-Host 'Enter - закрыть' }
    exit 1
}
if (-not $NoPause) { Read-Host 'Enter - закрыть' }
