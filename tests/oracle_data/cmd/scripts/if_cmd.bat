@echo off
if a==a echo 1
if a==A echo 2
if /i a==A echo 3
if not a==b echo 4
if "a b"=="a b" echo 5
if 10 gtr 9 echo 6
if 10 gtr 9a echo 7
if 010 equ 8 echo 8
if 0x10 equ 16 echo 9
if -1 lss 0 echo 10
if abc lss abd echo 11
if a lss B echo 12
if B lss a echo 12b
if /i a equ A echo 13
if 2 neq 3 echo 14
if 3 geq 3 echo 15
if 3 leq 2 (echo 16) else echo 17
if exist "%~f0" echo 18
if exist nofile echo 19
if exist C:\ echo 20
if exist C:\Windows\ echo 21
if exist C:\Windows echo 21b
if exist C:\Win*ws echo 21c
if defined path echo 22
if defined nope echo 23
cmd /c exit 5
if errorlevel 5 echo 24
if errorlevel 6 echo 25
if not errorlevel 6 echo 26
if errorlevel 0 echo 26b
cmd /c exit -1
if errorlevel 0 (echo 26c) else echo 26d
if cmdextversion 2 echo 27
if cmdextversion 3 echo 27b
if 1==1 if 2==2 echo 28
if 1==2 (echo no) else if 2==2 (echo 29)
if "%undefined%"=="" echo 30
if 1==1 (
  echo 31
) else (
  echo 32
)
if 1==2 (
  echo 33
) else (
  echo 34
)
if a==b echo 35 & echo 36
echo 37
if /I "ABC" == "abc" echo 38
if 1 == 1 echo 39
if 1== 1 echo 40
if 1 ==1 echo 41
if "1"==1 echo 42
if 2147483648 gtr 2147483647 echo 43
if 99999999999 equ 99999999998 echo 44
if 1.0 equ 1 echo 45
if 0 equ -0 echo 46
if 08 equ 8 echo 47
if 08 lss 1 echo 48
if " 1" equ 1 echo 49
if +1 equ 1 echo 50
if a lss a echo 51
if a leq a echo 52
if aa gtr a echo 53
if Z gtr a echo 54
if _ lss a echo 55
if - lss a echo 56
if 1 lss a echo 57
if a1 lss a2 echo 58
if a10 lss a9 echo 59
if é lss f echo 60
if errorlevel 1 if not errorlevel 2 echo 61
cmd /c exit 0
if not defined path (echo 62) else (echo 63)
if not exist nofile echo 64
if exist nofile (echo 65) else (echo 66)
if a==a (echo 67) else (echo 68) & echo 69
if a==b (echo 70) else echo 71 & echo 72
set "v=x"
if %v%==x echo 73
if [%undefined%]==[] echo 74
echo el=%errorlevel%
