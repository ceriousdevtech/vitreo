@echo off
echo 0=[%0] 1=[%1] 2=[%2] 3=[%3] 4=[%4] 5=[%5]
echo all=[%*]
echo t1=[%~1] t2=[%~2]
echo f0=[%~f0] dp0=[%~dp0] nx0=[%~nx0] n0=[%~n0] x0=[%~x0] d0=[%~d0] p0=[%~p0]
echo dpnx=[%~dpnx2]
shift
echo after shift 0=[%0] 1=[%1] all=[%*]
shift /2
echo after shift2 0=[%0] 1=[%1] 2=[%2] all=[%*]
shift
shift
shift
shift
shift
echo after many 0=[%0] 1=[%1]
