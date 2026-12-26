@echo off
nosuchcommand_zz
echo el=%errorlevel%
nosuchcommand_zz arg1 arg2 2>nul
echo el=%errorlevel%
"no such quoted"
echo el=%errorlevel%
C:\nope\nope.exe
echo el=%errorlevel%
.\nope.bat
echo el=%errorlevel%
nosuch.exe
echo el=%errorlevel%
echo ok
