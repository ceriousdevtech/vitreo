@echo off
rem DIFFERS: usage and /? texts are Vitreo's own (Microsoft's help prose is not reproduced)
rem /?
echo el=%errorlevel%
color zz
echo el=%errorlevel%
mklink
echo el=%errorlevel%
mklink /h onlyone
echo el=%errorlevel%
mklink /x a b
echo el=%errorlevel%
echo /?
echo el=%errorlevel%
set /?>nul
echo el=%errorlevel%
cmd /c exit 4
dir /?>nul
echo el=%errorlevel%
