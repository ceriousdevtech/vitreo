@echo off
set var=Hello World
echo [%var%]
echo [%VAR%]
echo [%vAr%]
echo [%undefined%]
echo [%var:~0,5%] [%var:~6%] [%var:~-5%] [%var:~0,-6%] [%var:~-5,2%] [%var:~20%] [%var:~0,0%] [%var:~,3%]
echo [%var:~-20%] [%var:~-20,3%] [%var:~3,-20%] [%var:~0x2%] [%var:~010%] [%var:~ 2%] [%var:~2, 3%]
echo [%var:World=There%] [%var:o=0%] [%var:*o=X%] [%var:l=%] [%var:WORLD=up%] [%var:*W=w%]
echo [%var:~a%]
echo [%var:~1,a%]
echo [%undefined:~1%] [%undefined:a=b%]
echo [%var] [%] [%%] [%%%]
echo [%var:x] [%var:~1]
echo [%var%%var%] [%%var%%]
set "q=a"b"
echo [%q%]
set empty=
echo [%empty%]
set "sp ace=has space"
echo [%sp ace%]
set trail =t
echo [%trail %] [%trail%]
set colon:name=c
echo [%colon:name%]
echo [%~1] [%1] [%*] [%9]
echo [%cmdextversion%]
echo [%errorlevel%]
cmd /c exit 7
echo [%errorlevel%]
set errorlevel=fake
echo [%errorlevel%]
set errorlevel=
echo [%errorlevel%]
set cd=fakecd
echo [%cd%]
set cd=
set RANDOM=r
echo [%random%]
set random=
set num=5
echo [%num:~0,1%]
set "pct=50%%"
echo [%pct%]
echo [%pct:%%=p%]
echo [%=x%]
