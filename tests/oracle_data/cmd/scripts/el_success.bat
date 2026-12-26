@echo off
echo a>el_a.txt
cmd /c exit 5
assoc .bat >nul
echo assoc=%errorlevel%
cmd /c exit 5
break
echo break=%errorlevel%
cmd /c exit 5
call rem
echo call=%errorlevel%
cmd /c exit 5
cd .
echo cd=%errorlevel%
cmd /c exit 5
chdir
echo chdir=%errorlevel%
cmd /c exit 5
cls >nul
echo cls=%errorlevel%
cmd /c exit 5
color 07
echo color=%errorlevel%
cmd /c exit 5
copy el_a.txt el_b.txt >nul
echo copy=%errorlevel%
cmd /c exit 5
date /t >nul
echo date=%errorlevel%
cmd /c exit 5
del el_b.txt
echo del=%errorlevel%
cmd /c exit 5
dir /b el_a.txt >nul
echo dir=%errorlevel%
cmd /c exit 5
echo x>nul
echo echo=%errorlevel%
cmd /c exit 5
endlocal
echo endlocal=%errorlevel%
cmd /c exit 5
for %%x in (1) do rem
echo for=%errorlevel%
cmd /c exit 5
ftype batfile >nul
echo ftype=%errorlevel%
cmd /c exit 5
goto l_15
:l_15
echo goto=%errorlevel%
cmd /c exit 5
if 1==1 rem
echo if=%errorlevel%
cmd /c exit 5
md el_d
echo md=%errorlevel%
cmd /c exit 5
mklink /h el_h.txt el_a.txt >nul
echo mklink=%errorlevel%
cmd /c exit 5
move el_a.txt el_m.txt >nul
echo move=%errorlevel%
cmd /c exit 5
path >nul
echo path=%errorlevel%
cmd /c exit 5
pause <nul >nul
echo pause=%errorlevel%
cmd /c exit 5
popd
echo popd=%errorlevel%
cmd /c exit 5
prompt $P$G
echo prompt=%errorlevel%
cmd /c exit 5
pushd .
echo pushd=%errorlevel%
cmd /c exit 5
rd el_d
echo rd=%errorlevel%
cmd /c exit 5
rem x
echo rem=%errorlevel%
cmd /c exit 5
ren el_m.txt el_a.txt
echo ren=%errorlevel%
cmd /c exit 5
set elzz=1
echo set=%errorlevel%
cmd /c exit 5
set elzz >nul
echo setdisp=%errorlevel%
cmd /c exit 5
set /a 1 >nul
echo seta=%errorlevel%
cmd /c exit 5
set /p elp=<el_a.txt
echo setp=%errorlevel%
cmd /c exit 5
setlocal
echo setlocal=%errorlevel%
cmd /c exit 5
shift
echo shift=%errorlevel%
cmd /c exit 5
start /b /wait cmd /c exit 0
echo start=%errorlevel%
cmd /c exit 5
time /t >nul
echo time=%errorlevel%
cmd /c exit 5
title x
echo title=%errorlevel%
cmd /c exit 5
type el_a.txt >nul
echo type=%errorlevel%
cmd /c exit 5
ver >nul
echo ver=%errorlevel%
cmd /c exit 5
verify >nul
echo verify=%errorlevel%
cmd /c exit 5
vol >nul
echo vol=%errorlevel%
cmd /c exit 5
call :sub
echo exitb=%errorlevel%
cmd /c exit 5
(rem)
echo blk=%errorlevel%
cmd /c exit 5
:notalabel
echo label=%errorlevel%
del el_h.txt
goto :eof
:sub
exit /b
