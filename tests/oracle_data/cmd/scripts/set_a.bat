@echo off
setlocal
set /a x=1+2*3
echo [%x%] el=%errorlevel%
set /a y=(1+2)*3, z=y/2
echo [%y%] [%z%]
set /a "m=7%%3"
echo [%m%]
set /a o=010, h=0x1F, n=-5, b=!0, t=~0, u=-(-3), c=!5
echo [%o%] [%h%] [%n%] [%b%] [%t%] [%u%] [%c%]
set /a s="1<<4", r="256>>2", a="12&10", p="12|3", q="12^10"
echo [%s%] [%r%] [%a%] [%p%] [%q%]
set /a big=2147483647+1, neg=-2147483648-1, mul=65536*65536
echo [%big%] [%neg%] [%mul%]
set /a k=5
set /a k+=3
echo [%k%]
set /a k-=1
echo [%k%]
set /a k*=4
echo [%k%]
set /a k/=3
echo [%k%]
set /a "k%%=4"
echo [%k%]
set /a "k<<=3"
echo [%k%]
set /a "k>>=1"
echo [%k%]
set /a "k&=6"
echo [%k%]
set /a "k|=9"
echo [%k%]
set /a "k^=3"
echo [%k%]
set /a w=undefinedzz+1
echo [%w%]
set expr=5+1
set /a v=expr*2
echo [%v%]
set /a v2=%expr%*2
echo [%v2%]
set /a 1/0
echo el=%errorlevel%
set /a 08
echo el=%errorlevel%
set /a 0x
echo el=%errorlevel%
set /a "("
echo el=%errorlevel%
set /a "1+"
echo el=%errorlevel%
set /a ")"
echo el=%errorlevel%
set /a
echo el=%errorlevel%
set /a "5%%0"
echo el=%errorlevel%
set /a  "  spaced  =  3 + 4  "
echo [%spaced%]
set /a "e=1,f=e+1,g=f*f"
echo [%e%] [%f%] [%g%]
set /a "j=3>2"
echo el=%errorlevel% [%j%]
set /a dv=-7/2, md=-7%%3
echo [%dv%] [%md%]
set /a 4294967296
echo el=%errorlevel%
set /a hx=0xFFFFFFFF, oc=037777777777
echo [%hx%] [%oc%]
set /a "x = (2+3) * (4-1)"
echo [%x%]
set /a "nest=((1))"
echo [%nest%]
set /a "aa=bb=4"
echo [%aa%] [%bb%]
set /a zz=1 2
echo el=%errorlevel%
cmd /c set /a 6*7
echo.
cmd /c set /a "q=2,q*3"
echo.
