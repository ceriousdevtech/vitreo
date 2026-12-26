@echo off
echo a>el_a.txt
cmd /c exit 0
cd nodirzz 2>nul
echo cd=%errorlevel%
cmd /c exit 0
md el_a.txt 2>nul
echo md=%errorlevel%
cmd /c exit 0
rd nodirzz 2>nul
echo rd=%errorlevel%
cmd /c exit 0
del nofilezz 2>nul
echo del=%errorlevel%
cmd /c exit 0
del 2>nul
echo delsyn=%errorlevel%
cmd /c exit 0
ren nofilezz x 2>nul
echo ren=%errorlevel%
cmd /c exit 0
move nofilezz x >nul 2>nul
echo move=%errorlevel%
cmd /c exit 0
copy nofilezz x >nul 2>nul
echo copy=%errorlevel%
cmd /c exit 0
type nofilezz 2>nul
echo type=%errorlevel%
cmd /c exit 0
dir /b nofilezz 2>nul
echo dir=%errorlevel%
cmd /c exit 0
pushd nodirzz 2>nul
echo pushd=%errorlevel%
cmd /c exit 0
popd
echo popd=%errorlevel%
cmd /c exit 0
set nozz_var 2>nul
echo set=%errorlevel%
cmd /c exit 0
set =x 2>nul
echo setsyn=%errorlevel%
cmd /c exit 0
set /a 1/0 2>nul
echo seta=%errorlevel%
cmd /c exit 0
set /p v=<nul
echo setp=%errorlevel%
cmd /c exit 0
call :nolabelzz 2>nul
echo call=%errorlevel%
cmd /c exit 0
goto :eof
echo goto=%errorlevel%
cmd /c exit 0
color 00
echo color=%errorlevel%
cmd /c exit 0
verify xx 2>nul
echo verify=%errorlevel%
cmd /c exit 0
vol Q: >nul 2>nul
echo vol=%errorlevel%
cmd /c exit 0
assoc .nozz 2>nul
echo assoc=%errorlevel%
cmd /c exit 0
ftype nozzfile 2>nul
echo ftype=%errorlevel%
cmd /c exit 0
mklink /h el_a.txt el_a.txt 2>nul
echo mklink=%errorlevel%
cmd /c exit 0
setlocal bad 2>nul
echo setlocal=%errorlevel%
cmd /c exit 0
start /b /wait cmd /c exit 7
echo start=%errorlevel%
cmd /c exit 0
rd 2>nul
echo rdsyn=%errorlevel%
cmd /c exit 0
type 2>nul
echo typesyn=%errorlevel%
cmd /c exit 0
ren 2>nul
echo rensyn=%errorlevel%
cmd /c exit 0
md 2>nul
echo mdsyn=%errorlevel%
cmd /c exit 0
move 2>nul
echo movesyn=%errorlevel%
cmd /c exit 0
cd a b c 2>nul
echo cdsyn=%errorlevel%
cmd /c exit 0
shift /x 2>nul
echo shift=%errorlevel%
cmd /c exit 0
title
echo title=%errorlevel%
cmd /c exit 0
prompt
echo prompt=%errorlevel%
cmd /c exit 0
path ;
echo path=%errorlevel%
cmd /c exit 0
cmd /c exit 9
echo exit=%errorlevel%
cmd /c exit 0
nosuchzz 2>nul
echo ext=%errorlevel%
cmd /c exit 0
C:\nodirzz\x.exe 2>nul
echo extpath=%errorlevel%
cmd /c exit 0
date /x 2>nul
echo date=%errorlevel%
cmd /c exit 0
time /x 2>nul
echo time=%errorlevel%
cmd /c exit 0
pause x <nul >nul
echo pause=%errorlevel%
echo ---
cmd /c exit 5
cd nodirzz 2>nul
echo cd=%errorlevel%
cmd /c exit 5
md el_a.txt 2>nul
echo md=%errorlevel%
cmd /c exit 5
rd nodirzz 2>nul
echo rd=%errorlevel%
cmd /c exit 5
del nofilezz 2>nul
echo del=%errorlevel%
cmd /c exit 5
del 2>nul
echo delsyn=%errorlevel%
cmd /c exit 5
ren nofilezz x 2>nul
echo ren=%errorlevel%
cmd /c exit 5
move nofilezz x >nul 2>nul
echo move=%errorlevel%
cmd /c exit 5
copy nofilezz x >nul 2>nul
echo copy=%errorlevel%
cmd /c exit 5
type nofilezz 2>nul
echo type=%errorlevel%
cmd /c exit 5
dir /b nofilezz 2>nul
echo dir=%errorlevel%
cmd /c exit 5
pushd nodirzz 2>nul
echo pushd=%errorlevel%
cmd /c exit 5
popd
echo popd=%errorlevel%
cmd /c exit 5
set nozz_var 2>nul
echo set=%errorlevel%
cmd /c exit 5
set =x 2>nul
echo setsyn=%errorlevel%
cmd /c exit 5
set /a 1/0 2>nul
echo seta=%errorlevel%
cmd /c exit 5
set /p v=<nul
echo setp=%errorlevel%
cmd /c exit 5
call :nolabelzz 2>nul
echo call=%errorlevel%
cmd /c exit 5
goto :eof
echo goto=%errorlevel%
cmd /c exit 5
color 00
echo color=%errorlevel%
cmd /c exit 5
verify xx 2>nul
echo verify=%errorlevel%
cmd /c exit 5
vol Q: >nul 2>nul
echo vol=%errorlevel%
cmd /c exit 5
assoc .nozz 2>nul
echo assoc=%errorlevel%
cmd /c exit 5
ftype nozzfile 2>nul
echo ftype=%errorlevel%
cmd /c exit 5
mklink /h el_a.txt el_a.txt 2>nul
echo mklink=%errorlevel%
cmd /c exit 5
setlocal bad 2>nul
echo setlocal=%errorlevel%
cmd /c exit 5
start /b /wait cmd /c exit 7
echo start=%errorlevel%
cmd /c exit 5
rd 2>nul
echo rdsyn=%errorlevel%
cmd /c exit 5
type 2>nul
echo typesyn=%errorlevel%
cmd /c exit 5
ren 2>nul
echo rensyn=%errorlevel%
cmd /c exit 5
md 2>nul
echo mdsyn=%errorlevel%
cmd /c exit 5
move 2>nul
echo movesyn=%errorlevel%
cmd /c exit 5
cd a b c 2>nul
echo cdsyn=%errorlevel%
cmd /c exit 5
shift /x 2>nul
echo shift=%errorlevel%
cmd /c exit 5
title
echo title=%errorlevel%
cmd /c exit 5
prompt
echo prompt=%errorlevel%
cmd /c exit 5
path ;
echo path=%errorlevel%
cmd /c exit 5
cmd /c exit 9
echo exit=%errorlevel%
cmd /c exit 5
nosuchzz 2>nul
echo ext=%errorlevel%
cmd /c exit 5
C:\nodirzz\x.exe 2>nul
echo extpath=%errorlevel%
cmd /c exit 5
date /x 2>nul
echo date=%errorlevel%
cmd /c exit 5
time /x 2>nul
echo time=%errorlevel%
cmd /c exit 5
pause x <nul >nul
echo pause=%errorlevel%
