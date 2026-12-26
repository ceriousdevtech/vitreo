@echo off
ver
echo el=%errorlevel%
verify
verify on
verify
verify off
verify bad
echo el=%errorlevel%
verify
break
echo el=%errorlevel%
break on
break
title probe title
echo el=%errorlevel%
cls>cls.txt
for %%f in (cls.txt) do echo clssize=%%~zf
set "PATH=C:\one;C:\two"
path
path C:\three
path
echo [%PATH%]
path ;
path
echo el=%errorlevel%
set PATH=%SystemRoot%\system32;%SystemRoot%
prompt $P$G
echo [%PROMPT%]
prompt x$Gy
echo [%PROMPT%]
prompt
echo [%PROMPT%]
rem anything & echo not shown
:: double colon comment
echo after comments
pause<nul
echo.
echo el=%errorlevel%
echo y>yes.txt
pause<yes.txt
echo el=%errorlevel%
color 1f
echo el=%errorlevel%
color 11
echo el=%errorlevel%
color
echo el=%errorlevel%
date /t >nul
echo el=%errorlevel%
time /t >nul
echo el=%errorlevel%
echo [%date:~0,0%] [%time:~0,0%]
echo %random%>nul
if %random% geq 0 if %random% leq 32767 echo random ok
echo [%cmdcmdline:~0,0%]
echo [%cmdextversion%]
echo [%highestnumanodenumber%]
echo [%__appdir__:~-9%]
echo [%=exitcode%]
cmd /c exit 255
echo [%=exitcode%] [%=exitcodeascii%]
cmd /c exit 65
echo [%=exitcode%] [%=exitcodeascii%]
echo [%=c:%]
type nul
echo el=%errorlevel%
type nul>empty.txt
for %%f in (empty.txt) do echo emptysize=%%~zf
copy nul nul2.txt >nul
for %%f in (nul2.txt) do echo nul2size=%%~zf
echo el=%errorlevel%
exit /b 0
