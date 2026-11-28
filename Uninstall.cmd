@echo off
rem Splitwide uninstaller. Double-click; Windows will ask for admin rights.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0setup\uninstall.ps1" %*
