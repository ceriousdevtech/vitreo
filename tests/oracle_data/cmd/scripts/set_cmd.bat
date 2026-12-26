@echo off
setlocal
set zzq1=1
set zzq2=2
set zzq
echo el=%errorlevel%
set zzqnone
echo el=%errorlevel%
set "zzq3=three" extra
set zzq3
set zzq4="quoted"
set zzq4
set zzq5 = spaced
set "zzq5 "
set zzq1=
set zzq
set =x
echo el=%errorlevel%
set "zzq6=a^&b"
set zzq6
set zzq7=a^&b
set zzq7
set "zzq8=quote"in"
set zzq8
set "zzq9
set zzq9
set "zzqA=x
set zzqA
set zzqB=a;b
set ZZQB
set zzqC=trailing   
set zzqC
echo [%zzqC%]
set "zzqD=x" & set zzqD
set zzqE==eq
set zzqE
set zzqF=b=c
set zzqF
set /?>nul
echo el=%errorlevel%
set zzq 2>nul
cmd /c exit 3
set zzq1=v
echo el=%errorlevel%
cmd /c exit 3
set nothere_zz 2>nul
echo el=%errorlevel%
