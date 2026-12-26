@echo off
md fc
cd fc
md a
echo el=%errorlevel%
md a
echo el=%errorlevel%
md b\c\d
echo el=%errorlevel%
mkdir e f
echo el=%errorlevel%
md "g h"
echo el=%errorlevel%
echo data>file1.txt
echo more>file2.txt
copy file1.txt copy1.txt
echo el=%errorlevel%
copy file1.txt a
echo el=%errorlevel%
copy file1.txt a\
copy nofile.txt x.txt
echo el=%errorlevel%
copy file1.txt+file2.txt cat.txt
type cat.txt
copy /b file1.txt+file2.txt catb.txt
type catb.txt
copy *.txt a
echo el=%errorlevel%
copy file1.txt file1.txt
echo el=%errorlevel%
copy /y file2.txt copy1.txt
type copy1.txt
copy file1.txt
echo el=%errorlevel%
copy
echo el=%errorlevel%
ren copy1.txt renamed.txt
echo el=%errorlevel%
ren nofile.txt x.txt
echo el=%errorlevel%
ren renamed.txt file1.txt
echo el=%errorlevel%
ren renamed.txt sub\bad.txt
echo el=%errorlevel%
rename renamed.txt r2.txt
echo el=%errorlevel%
ren *.zz *.yy
echo el=%errorlevel%
move r2.txt a
echo el=%errorlevel%
move a\r2.txt moved.txt
echo el=%errorlevel%
move nofile.txt x
echo el=%errorlevel%
move e e2
echo el=%errorlevel%
move /y moved.txt file2.txt
echo el=%errorlevel%
del moved.txt
echo el=%errorlevel%
del nofile.txt
echo el=%errorlevel%
del a\*.txt
echo el=%errorlevel%
del /q b
echo el=%errorlevel%
erase cat.txt catb.txt
echo el=%errorlevel%
del
echo el=%errorlevel%
del /s /q nomatch.zz
echo el=%errorlevel%
echo s>a\s1.txt
md a\x
echo s>a\x\s2.txt
del /s /q a\*.txt
echo el=%errorlevel%
rd f
echo el=%errorlevel%
rd f
echo el=%errorlevel%
rd a
echo el=%errorlevel%
rd /s /q a
echo el=%errorlevel%
rmdir "g h"
echo el=%errorlevel%
rd b
echo el=%errorlevel%
rd /s /q b
echo el=%errorlevel%
rd
echo el=%errorlevel%
type file1.txt file2.txt
echo el=%errorlevel%
type *.txt
echo el=%errorlevel%
type e2
echo el=%errorlevel%
dir /b
cd ..
