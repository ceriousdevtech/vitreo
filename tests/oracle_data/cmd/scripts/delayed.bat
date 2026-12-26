@echo off
setlocal enabledelayedexpansion
set v=one
echo [!v!] [%v%]
set v=two & echo [!v!] [%v%]
(set v=three
echo [!v!] [%v%])
echo [!undefined!] [!] [!!] [!v]
echo bang^^!
echo "bang^!"
echo caret^^^^
echo "caret^^"
echo excl^!mark
set "s=a!b"
echo [!s!]
set x=Hello
echo [!x:~1,3!] [!x:l=L!] [!x:~-2!]
for %%i in (1 2 3) do (set c=%%i & echo c=!c!)
set i=0
for /l %%n in (1,1,3) do set /a i+=%%n
echo i=!i!
for %%x in (!v!) do echo for [%%x]
set "n=v"
echo [!%n%!]
call echo [%%v%%] [!v!]
echo ^!v^!
echo %%v%%
setlocal disabledelayedexpansion
echo [!v!]
endlocal
set "p=50%%"
echo [!p!]
for /f "delims=" %%l in ("a!b") do echo f [%%l]
set "e=x^!"
echo [!e!]
echo !v!!v!
echo !v:e=E!
