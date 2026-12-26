@echo off
echo hello| (set /p v= & call echo got [%%v%%])
echo el=%errorlevel%
(echo a & echo b)| (set /p x= & call echo first [%%x%%])
cmd /c exit 3 | cmd /c exit 4
echo el=%errorlevel%
cmd /c exit 3 | echo x
echo el=%errorlevel%
echo one | cmd /c exit 5
echo el=%errorlevel%
echo a | echo b | echo c
echo %%cmdcmdline:~0,0%%| (set /p v= & call echo z [%%v%%])
echo pipe& echo amp
