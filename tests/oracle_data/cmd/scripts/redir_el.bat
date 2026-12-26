@echo off
cmd /c exit 5
echo x >C:\nodirzz\x.txt
echo el=%errorlevel%
cmd /c exit 5
echo x <nofile.txt
echo el=%errorlevel%
cmd /c exit 5
echo x >C:\nodirzz\x.txt || echo or ran
echo el=%errorlevel%
cmd /c exit 5
echo x >C:\nodirzz\x.txt && echo and ran
echo el=%errorlevel%
echo in>in.txt
cmd /c exit 5
set /p v=<in.txt
echo el=%errorlevel% [%v%]
cmd /c exit 5
set /p v=<nul
echo el=%errorlevel% [%v%]
cmd /c exit 5
set /p "w=prompt text: "<nul
echo.
echo el=%errorlevel% [%w%]
set /p =no newline<nul
echo .
cmd /c exit 5
(echo x) >C:\nodirzz\y.txt
echo el=%errorlevel%
cmd /c exit 5
cmd /c exit 0 >C:\nodirzz\z.txt
echo el=%errorlevel%
cmd /c exit 5
nosuchzz >C:\nodirzz\z.txt
echo el=%errorlevel%
