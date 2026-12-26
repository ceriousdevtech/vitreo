@echo off
setlocal
md ffdir 2>nul
cd ffdir
(echo line one
echo ;comment
echo   indented   words
echo.
echo a,b,c
echo x;y
echo last line)>data.txt
for /f %%a in (data.txt) do echo [%%a]
for /f "tokens=*" %%a in (data.txt) do echo t* [%%a]
for /f "tokens=1,2" %%a in (data.txt) do echo t12 [%%a] [%%b]
for /f "tokens=2*" %%a in (data.txt) do echo t2* [%%a] [%%b]
for /f "tokens=1-3 delims=," %%a in (data.txt) do echo d [%%a] [%%b] [%%c]
for /f "delims=" %%a in (data.txt) do echo nodelim [%%a]
for /f "skip=2 delims=" %%a in (data.txt) do echo skip [%%a]
for /f "eol=a delims=" %%a in (data.txt) do echo eol [%%a]
for /f "eol= delims=" %%a in (data.txt) do echo eol2 [%%a]
for /f "tokens=1,3 delims= " %%a in (data.txt) do echo t13 [%%a] [%%b]
for /f "tokens=3,1" %%a in (data.txt) do echo t31 [%%a] [%%b]
for /f "tokens=1*" %%x in ("hello big world") do echo str [%%x] [%%y]
for /f %%x in ("a b" "c d") do echo strs [%%x]
for /f "usebackq delims=" %%x in ("data.txt") do echo ubq [%%x]
for /f "usebackq" %%x in (`echo back quoted`) do echo ubq2 [%%x]
for /f "usebackq" %%x in ('single quoted') do echo ubq3 [%%x]
for /f "delims=" %%x in ('echo cmd out^& echo second') do echo cmd [%%x]
for /f "tokens=2 delims==" %%x in ('set zzunique 2^>nul') do echo none [%%x]
set zzunique=val
for /f "tokens=2 delims==" %%x in ('set zzunique') do echo set [%%x]
for /f %%x in (nofile.txt) do echo nf [%%x]
echo el=%errorlevel%
for /f "tokens=1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26" %%a in ("1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23 24 25 26") do echo many [%%a] [%%z]
for /f "tokens=1-3*" %%a in ("w1 w2 w3 w4 w5") do echo rng [%%a] [%%b] [%%c] [%%d]
for /f "tokens=1 delims=xy" %%a in ("axbyc") do echo xy [%%a]
for /f "delims=, tokens=2" %%a in ("p,,q,r") do echo cc [%%a]
for /f "badopt" %%a in ("x") do echo bad
echo el=%errorlevel%
for /f "tokens=2" %%a in ("onlyone") do echo nomatch [%%a]
for /f "skip=1" %%a in ("one") do echo skipall [%%a]
(echo first) > one.txt
(echo second) > two.txt
for /f %%a in (one.txt two.txt) do echo multi [%%a]
for /f "tokens=*" %%a in ("   lead") do echo lead [%%a]
for /f "tokens=* delims=" %%a in ("   lead2") do echo lead2 [%%a]
for /f "delims=" %%a in ('cmd /c exit 3') do echo x
echo el=%errorlevel%
for /f "delims=" %%a in ('nosuchzz 2^>^&1') do echo err [%%a]
cd ..
