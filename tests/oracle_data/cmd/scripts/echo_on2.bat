if a==b echo x
if /i a==b echo x
if not a==b echo y
if /i not a==b echo y2
if a equ b echo x
if 1 LSS 2 echo z
if exist nofile echo x
if not exist nofile echo w
if defined path echo v
if errorlevel 1 echo x
if not errorlevel 1 echo u
if cmdextversion 2 echo t
if "a b"=="a b" (echo s) else echo r
if 1==2 (echo q) else (echo p
echo p2)
for /l %%i in (1,1,2) do echo %%i
for /f "tokens=1" %%i in ("a b") do echo %%i
for /d %%i in (nomatchzz*) do echo %%i
for /r . %%i in (nomatchzz) do echo %%i
for %%i in (a) do if %%i==a echo yes
echo a | echo b
echo a 2>&1 1>nul
echo a 2>>nul
echo a <nul
echo a>nul 2>nul
(echo a & echo b) & (echo c)
(echo a) && (echo b) || echo c
@echo off
