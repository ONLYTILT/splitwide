@echo off
rem Splitwide installer. Double-click; Windows will ask for admin rights.
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0setup\install.ps1" %*
