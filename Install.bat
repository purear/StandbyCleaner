@echo off
rem ============================================================
rem  StandbyCleaner - install as an auto-start service.
rem  Also disables SysMain/Superfetch, which keeps refilling the
rem  standby list. A plain double-click is enough: the program
rem  requests administrator rights itself (UAC prompt).
rem ============================================================
"%~dp0StandbyCleaner.exe" -install
echo.
pause
