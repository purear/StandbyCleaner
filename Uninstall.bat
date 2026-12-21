@echo off
rem ============================================================
rem  StandbyCleaner - stop and remove the service, and restore
rem  the original start type of SysMain/Superfetch.
rem  A plain double-click is enough: the program requests
rem  administrator rights itself (UAC prompt).
rem ============================================================
"%~dp0StandbyCleaner.exe" -uninstall
echo.
pause
