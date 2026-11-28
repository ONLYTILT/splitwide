# Собирает dist\Splitwide.zip: готовый exe + установщик. Пользователю не нужны компиляторы:
# распаковать и запустить Install.cmd.
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
& cmd /c "`"$root\splitwide\build.cmd`""
if ($LASTEXITCODE -ne 0) { throw 'build failed' }

$stage = Join-Path $root 'dist\Splitwide'
Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force "$stage\setup" | Out-Null
Copy-Item "$root\splitwide\build\splitwide.exe", "$root\Install.cmd", "$root\Uninstall.cmd", "$root\README.md", "$root\README.en.md" $stage
Copy-Item "$root\setup\install.ps1", "$root\setup\uninstall.ps1" "$stage\setup"

$zip = Join-Path $root 'dist\Splitwide.zip'
Remove-Item $zip -Force -ErrorAction SilentlyContinue
Compress-Archive -Path "$stage\*" -DestinationPath $zip
Write-Output $zip
