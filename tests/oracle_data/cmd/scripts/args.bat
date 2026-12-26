@echo off
echo hello>afile.txt
call "%~dp0args_target.bat" a "b c" d=e f,g h;i "" j
call "%~dp0args_target.bat"
call "%~dp0args_target.bat" afile.txt "afile.txt"
call "%~dp0args_target.bat" "quoted""inner" ^& x
call "%~dp0args_target.bat" 1 2 3 4 5 6 7 8 9 10 11
call "%~dp0args_target.bat" /flag -x
call "%~dp0args_target.bat" "un closed
for %%f in (afile.txt) do echo z=[%%~zf] a=[%%~af] s=[%%~sf] sx=[%%~snxf]
for %%f in (nofile.zz) do echo nz=[%%~zf] na=[%%~af] nf=[%%~nxf]
for %%f in (cmd.exe) do echo pathsearch=[%%~$PATH:f]
for %%f in (nosuch.zz) do echo pathmiss=[%%~$PATH:f]
for %%f in (afile.txt) do echo dollar=[%%~dp$PATH:f]
