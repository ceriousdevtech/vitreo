@echo off
md ml
cd ml
echo target>t.txt
md tdir
mklink /h hard.txt t.txt
echo el=%errorlevel%
type hard.txt
mklink /j junc tdir
echo el=%errorlevel%
mklink /h hard.txt t.txt
echo el=%errorlevel%
rd junc
del hard.txt
cd ..
