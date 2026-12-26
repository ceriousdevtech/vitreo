@echo off
cmd/c echo [%%cmdcmdline%%]
"cmd" /c echo [%%cmdcmdline%%]
cmd /c echo [%%cmdcmdline%%]   
cmd	/c echo [%%cmdcmdline%%]
cmd,/c echo [%%cmdcmdline%%]
%COMSPEC% /c echo [%%cmdcmdline%%]
cmd.exe /c echo [%%cmdcmdline%%]
C:\Windows\System32\cmd /c echo [%%cmdcmdline%%]
cmd /c "echo [%%cmdcmdline%%]"
cmd /c call echo [%%cmdcmdline%%]
set /a "u=(1"
echo el=%errorlevel%
set /a "u=1)"
echo el=%errorlevel%
