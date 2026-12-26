@echo off
md "cd test\sub dir"
cd
chdir
cd "cd test"
echo [%cd:~-7%]
cd sub dir
echo [%cd:~-7%]
cd ..
echo [%cd:~-7%]
cd..
echo [%cd:~-7%]
cd "cd test\sub dir"
cd ..\..
cd nodirzz
echo el=%errorlevel%
cd /d nodirzz
echo el=%errorlevel%
cd "cd test" 
echo [%cd:~-7%]
cd \
echo [%cd%]
cd /d C:\Windows
echo [%cd%]
cd C:\
echo [%cd%]
cd /d %~dp0
cd /d C:\vcmdprobe\work\cd_cmd
echo [%__CD__:~-8%]
pushd "cd test"
echo [%cd:~-7%]
pushd "sub dir"
echo [%cd:~-7%]
popd
echo [%cd:~-7%]
popd
echo [%cd:~-6%]
popd
echo el=%errorlevel%
pushd nodirzz
echo el=%errorlevel%
pushd
echo el=%errorlevel%
cd /D "cd test"
echo [%cd:~-7%]
cd/d ..
echo [%cd:~-6%]
cd cd test\sub dir
echo [%cd:~-7%]
cd /d C:\vcmdprobe\work\cd_cmd
chdir "cd test"\"sub dir"
echo el=%errorlevel% [%cd:~-7%]
cd /d C:\vcmdprobe\work\cd_cmd
cd "cd test\sub dir\"
echo [%cd:~-7%]
cd /d C:\vcmdprobe\work\cd_cmd
cd "CD TEST"
echo [%cd:~-7%]
cd /d C:\vcmdprobe\work\cd_cmd
cd .
echo [%cd:~-6%]
cd C:
echo [%cd:~-6%]
cd /d C:\vcmdprobe\work\cd_cmd
cd C:nodir
echo el=%errorlevel%
