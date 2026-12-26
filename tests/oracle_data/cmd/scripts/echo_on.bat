echo a
echo b & echo c
echo d && echo e
echo f || echo g
echo h>nul
echo i 2>nul
echo i2 2>nul >nul
>nul echo j
(echo k
echo l)
if 1==1 (echo m) else (echo n)
if 1==1 echo o
for %%x in (1 2) do echo %%x
for %%x in (3) do (echo %%x
echo four)
set x=1
@echo p
rem a comment
rem
:label
echo q ^& r
echo "s & t"
echo   spaced   args  
  echo leading
echo tab	tab
echo trail ;
call :sub arg1
goto :end
:sub
echo in sub %1
goto :eof
:end
echo off
echo done
