@echo off
set outer=1
setlocal
set outer=2
set inner=x
echo [%outer%] [%inner%]
endlocal
echo [%outer%] [%inner%]
setlocal enabledelayedexpansion
set d=delayed
echo [!d!] [%d%]
endlocal
echo [!d!]
setlocal disabledelayedexpansion
echo [!d!]
endlocal
md sldir 2>nul
setlocal
cd sldir
echo cd=[%cd:~-5%]
endlocal
echo cd=[%cd:~-5%]
setlocal
setlocal
set n=2
endlocal
echo n=[%n%]
endlocal
endlocal
echo el=%errorlevel%
setlocal enableextensions
echo el=%errorlevel%
setlocal badarg
echo el=%errorlevel%
endlocal
setlocal enabledelayedexpansion enableextensions
set x=1
echo [!x!]
endlocal
call :impl
echo leak=[%leak%]
setlocal
set leak2=y
goto :after
:after
echo leak2=[%leak2%]
endlocal
echo leak2=[%leak2%]
set a=1
setlocal & set a=2
echo a=[%a%]
endlocal & set a=%a%-back
echo a=[%a%]
goto :eof
:impl
setlocal
set leak=x
goto :eof
