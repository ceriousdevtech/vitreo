@echo off
rem NORMALIZE: banner
(echo echo hello
echo set ix=1
echo echo [%%ix%%]
echo.
echo rem note
echo echo %%undefined_zz%%
echo prompt $N$G$Q$$$L$B$A$C$F$S$H!$+x
echo prompt [$P]$_$G
echo prompt
echo cd
echo exit 5)>cmds.txt
cmd /d <cmds.txt
echo el=%errorlevel%
(echo @echo off
echo echo silent)>cmds2.txt
cmd /d /q <cmds2.txt
echo el=%errorlevel%
(echo echo no exit at end)>cmds3.txt
cmd /d <cmds3.txt
echo el=%errorlevel%
(echo if 1==1 ^(
echo echo multi
echo ^)
echo echo ^^
echo continued
echo exit)>cmds4.txt
cmd /d <cmds4.txt
echo el=%errorlevel%
