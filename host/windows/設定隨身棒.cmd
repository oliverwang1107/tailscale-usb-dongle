@echo off
chcp 65001 >nul
if not exist "%~dp0Easy-Dongle.ps1" echo 請先把整個資料夾解壓縮，再點兩下這個檔案。& pause & exit /b 1
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoProfile -ExecutionPolicy Bypass -File "%~dp0Easy-Dongle.ps1" -Action Setup
if errorlevel 1 pause
