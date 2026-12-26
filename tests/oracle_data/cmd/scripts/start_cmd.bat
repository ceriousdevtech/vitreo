@echo off
start /b /wait cmd /c exit 3
echo el=%errorlevel%
start "my title" /b /wait cmd /c echo titled
echo el=%errorlevel%
start /b /wait /d "%SystemRoot%" cmd /c cd
start /wait /b cmd /c "exit 4"
echo el=%errorlevel%
md sd 2>nul
(echo @echo off
echo echo batch via start [%%1])>sd\sb.bat
start /b /wait sd\sb.bat arg
echo el=%errorlevel%
