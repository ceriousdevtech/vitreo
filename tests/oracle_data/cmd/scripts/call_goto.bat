@echo off
echo start
call :sub one "two three"
echo back el=%errorlevel%
call :ret 5
echo ret el=%errorlevel%
call :ret
echo ret0 el=%errorlevel%
goto skip
echo not shown
:skip
echo skipped
goto :skip2
:skip2
echo skip2
goto SKIP3
:skip3
echo case-insens
goto skip4 extra words
:skip4
echo skip4
goto:skip5
:skip5
echo skip5
call :nest
echo after nest
call echo called echo %%cd:~0,0%%x
set v=val
call echo [%%v%%]
call set v2=%%v%%
echo v2=[%v2%]
call :args a b c d
(goto inblock
echo noblock)
:inblock
echo inblock
call :lbl_with_args "x y"
echo el=%errorlevel%
call :missing_label
echo el=%errorlevel%
call
echo el=%errorlevel%
call :eof
echo el=%errorlevel%
call nosuchzz_cmd
echo el=%errorlevel%
echo [%0]
call :zero
goto :eof
:sub
echo sub 0=[%0] 1=[%1] 2=[%2] ~2=[%~2] all=[%*]
goto :eof
:ret
exit /b %1
:nest
echo in nest
call :nest2
echo nest back
goto :eof
:nest2
echo in nest2
exit /b
:args
shift
echo args [%1] [%*]
goto :eof
:lbl_with_args
echo lwa [%1] f=[%~f0]
exit /b 2
:zero
echo zero [%0] [%~nx0]
goto :eof
