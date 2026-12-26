@echo off
md "x y" 2>nul
(echo @echo off
echo echo t.bat [%%*])>"x y\t.bat"
cmd /c echo plain
cmd /c "echo a & echo b"
cmd /c ""x y\t.bat" arg1 "arg 2""
cmd /s /c ""x y\t.bat" s"
cmd /c "x y\t.bat" q
cmd /c   echo   spaced
cmd /c"echo nospace"
cmd /cecho glued
cmd /C echo upper
cmd /v:on /c "set x=1&echo [!x!]"
cmd /v:off /c "set x=1&echo [!x!]"
cmd /v /c "set x=2&echo [!x!]"
cmd /e:off /c "echo [%%~dp0]"
cmd /e:off /c "set /a 1+1"
echo.
cmd /q /c echo quiet
cmd /d /q /c echo dq
cmd /c "echo """
cmd /c ""echo" x"
cmd /c """echo"" y"
cmd /c "echo "a" "b""
cmd /s /c "echo "a" "b""
cmd /c echo "a" "b"
cmd /c
echo el=%errorlevel%
cmd /k "echo kept & exit"
echo el=%errorlevel%
cmd /k "echo kept2 & exit /b 3"
echo el=%errorlevel%
cmd /u /c echo uni>u.txt
for %%f in (u.txt) do echo usize=%%~zf
cmd /a /c echo ansi>a.txt
for %%f in (a.txt) do echo asize=%%~zf
cmd /u /c "set /a 7"> u2.txt
for %%f in (u2.txt) do echo u2size=%%~zf
cmd /c echo %%cmdcmdline:~-20%%
cmd /c echo [%%cmdcmdline%%]
cmd /x /c echo x
cmd /y /c echo y
cmd /f:on /c echo f
cmd /t:0a /c echo t
cmd /c /c echo double
cmd /c echo /c inner
cmd "/c echo quoted switch"
cmd /c^ echo caret
cmd /c "exit 3" & echo el=%errorlevel%
cmd /c "(echo blk) & (echo blk2)"
cmd /c set zz_child=1 & echo zz_child=[%zz_child%]
cmd /c "echo %%undefined_zz%%"
cmd /c "echo 50%%%%"
