@echo off
md fdir 2>nul
cd fdir
echo a>a.txt
echo bb>b.txt
echo c>c.log
md sub1
md sub2
echo d>sub1\d.txt
md sub1\deep
echo e>sub1\deep\e.txt
for %%x in (1 2 3) do echo [%%x]
for %%x in (one,two;three=four	five) do echo [%%x]
for %%x in ("a b" c) do echo [%%x] [%%~x]
for %%x in (*.txt) do echo file [%%x]
for %%x in (*.log) do echo log [%%x]
for %%x in (*.*) do echo all [%%x]
for %%x in (*.nomatch) do echo none [%%x]
for %%x in (literal *.txt) do echo mix [%%x]
for %%x in (sub1\*.txt) do echo path [%%x]
for /d %%x in (*) do echo dir [%%x]
for /d %%x in (s*) do echo sdir [%%x]
for /r %%x in (*.txt) do echo r [%%x]
for /r sub1 %%x in (*.txt) do echo r2 [%%x]
for /r %%x in (.) do echo r3 [%%x]
for /r %%x in (lit) do echo r4 [%%x]
for /d /r %%x in (*) do echo dr [%%x]
for /l %%x in (1,1,3) do echo l [%%x]
for /l %%x in (5,-2,0) do echo l2 [%%x]
for /l %%x in (1,1,0) do echo l3 [%%x]
for /l %%x in (1 2 3) do echo l4 [%%x]
for /l %%x in (3) do echo l5 [%%x]
for /l %%x in (1,1,100) do (echo l6 [%%x] & goto l6done)
:l6done
for /l %%x in (0x10,1,17) do echo l7 [%%x]
for %%x in (a.txt) do echo mods [%%~nx] [%%~xx] [%%~nxx] [%%~zx] [%%~ax]
for %%x in (a.txt) do echo full [%%~fx] [%%~dx] [%%~px] [%%~dpx]
for %%x in ("q uoted.txt") do echo q [%%~x] [%%~nx]
for %%A in (x) do for %%B in (y z) do echo nest [%%A%%B]
for %%x in (1 2) do (
  echo blk %%x
  echo blk2 %%x
)
for %%x in () do echo empty [%%x]
for %%a in (1) do echo [%%a] [%%A] [%%b]
for %%~ in (1) do echo t
for %%x in (a) do echo [%%~$PATH:x]
set "v=from var"
for %%x in (%v%) do echo var [%%x]
for %%x in (1 2 3) do if %%x==2 echo two
for %%x in (a?.txt ?.txt) do echo q [%%x]
cd ..
