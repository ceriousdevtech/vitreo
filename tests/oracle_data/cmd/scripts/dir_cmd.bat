@echo off
md dd
cd dd
echo 1>a.txt
echo 22>b.log
echo 333>c.txt
md zdir
md adir
echo x>zdir\in.txt
dir /b
echo el=%errorlevel%
dir /b *.txt
dir /b /a:d
dir /b /ad
dir /b /a-d
dir /b /on
dir /b /o-n
dir /b /oe
dir /b /os
dir /b /o-s
dir /b /og
dir /b /ogn
dir /b /s
dir /b /s *.txt
dir /b nomatch.zz
echo el=%errorlevel%
dir /b nodir\x
echo el=%errorlevel%
dir /b zdir
dir /b /l
dir /b a.txt c.txt
dir /b /x
dir /b /a
dir /b /a:-d-h
dir /b /oX
echo el=%errorlevel%
dir /b /z
echo el=%errorlevel%
cd ..
