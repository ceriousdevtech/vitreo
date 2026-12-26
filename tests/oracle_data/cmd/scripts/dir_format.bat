@echo off
rem NORMALIZE: dir
md df
cd df
echo 1>a.txt
echo 22222>bigname_file.txt
md sub
echo x>sub\in.txt
dir
dir /w
dir /d
dir /s
dir *.txt
dir /-c
dir /a-d
dir nomatch.zz
echo el=%errorlevel%
dir /n
dir /4
dir /tc
cd ..
