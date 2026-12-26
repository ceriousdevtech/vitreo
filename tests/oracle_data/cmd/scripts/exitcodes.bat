@echo off
(echo exit /b 3)>e1.bat
(echo exit 4)>e2.bat
(echo @echo off
echo nosuchzz 2^>nul)>e3.bat
(echo @echo off
echo cmd /c exit 6
echo echo x^>nul)>e4.bat
(echo @echo off
echo cmd /c exit 7)>e5.bat
(echo @echo off
echo exit /b)>e6.bat
(echo @echo off
echo call :x
echo exit /b
echo :x
echo exit /b 9)>e7.bat
(echo @echo off
echo cmd /c exit 2
echo goto :eof)>e8.bat
cmd /c e1.bat
echo e1=%errorlevel%
cmd /c e2.bat
echo e2=%errorlevel%
cmd /c e3.bat
echo e3=%errorlevel%
cmd /c e4.bat
echo e4=%errorlevel%
cmd /c e5.bat
echo e5=%errorlevel%
cmd /c e6.bat
echo e6=%errorlevel%
cmd /c e7.bat
echo e7=%errorlevel%
cmd /c e8.bat
echo e8=%errorlevel%
cmd /c "exit /b 7"
echo c1=%errorlevel%
cmd /c exit 300
echo c2=%errorlevel%
cmd /c exit -2
echo c3=%errorlevel%
cmd /c exit abc
echo c4=%errorlevel%
cmd /c exit 4294967295
echo c5=%errorlevel%
cmd /c exit 0x10
echo c6=%errorlevel%
cmd /c "nosuchzz 2>nul"
echo c7=%errorlevel%
cmd /c "echo x>nul & cmd /c exit 3"
echo c8=%errorlevel%
cmd /c "cmd /c exit 3 & echo x>nul"
echo c9=%errorlevel%
cmd /c "cmd /c exit 3 || echo or>nul"
echo c10=%errorlevel%
cmd /c "cmd /c exit 3 && echo and"
echo c11=%errorlevel%
cmd /c exit /b 12 extra
echo c12=%errorlevel%
cmd /c "set /a 1/0 >nul 2>&1"
echo c13=%errorlevel%
cmd /c "type nofile 2>nul"
echo c14=%errorlevel%
cmd /c "cd nodir 2>nul"
echo c15=%errorlevel%
cmd /c "del nofile 2>nul"
echo c16=%errorlevel%
cmd /c "md e1.bat 2>nul"
echo c17=%errorlevel%
cmd /c echo x>nul
echo c18=%errorlevel%
cmd /c "cmd /c exit 5 & rem"
echo c19=%errorlevel%
cmd /c "cmd /c exit 5 & set zzz=1"
echo c20=%errorlevel%
cmd /c "cmd /c exit 5 & ver>nul"
echo c21=%errorlevel%
cmd /c "cmd /c exit 5 & echo.>nul"
echo c22=%errorlevel%
cmd /c "cmd /c exit 5 & cd ."
echo c23=%errorlevel%
cmd /c "cmd /c exit 5 & if 1==1 rem"
echo c24=%errorlevel%
cmd /c "cmd /c exit 5 & title t"
echo c25=%errorlevel%
cmd /c "cmd /c exit 5 & set /a 2 >nul"
echo c26=%errorlevel%
cmd /c "cmd /c exit 5 & setlocal"
echo c27=%errorlevel%
cmd /c "cmd /c exit 5 & md newdir"
echo c28=%errorlevel%
cmd /c "cmd /c exit 5 & type e1.bat >nul"
echo c29=%errorlevel%
cmd /c "cmd /c exit 5 & verify >nul"
echo c30=%errorlevel%
cmd /c "cmd /c exit 5 & path >nul"
echo c31=%errorlevel%
cmd /c "cmd /c exit 5 & for %%x in (1) do rem"
echo c32=%errorlevel%
cmd /c "cmd /c exit 5 & pushd . & popd"
echo c33=%errorlevel%
cmd /c "cmd /c exit 5 & dir /b e1.bat >nul"
echo c34=%errorlevel%
cmd /c "cmd /c exit 5 & copy e1.bat e9.bat >nul"
echo c35=%errorlevel%
cmd /c "cmd /c exit 5 & (rem)"
echo c36=%errorlevel%
cmd /c "cmd /c exit 5 & echo off"
echo c37=%errorlevel%
cmd /c "cmd /c exit 5 & shift"
echo c38=%errorlevel%
cmd /c "cmd /c exit 5 & set zzq_not_def 2>nul"
echo c39=%errorlevel%
cmd /c "cmd /c exit 5 & call rem"
echo c40=%errorlevel%
cmd /c "cmd /c exit 5 & goto :eof"
echo c41=%errorlevel%
