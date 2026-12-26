@echo off
echo one>r1.txt
echo two>>r1.txt
type r1.txt
echo three 1>r2.txt
type r2.txt
echo four >r3.txt
type r3.txt
>r4.txt echo five
type r4.txt
echo six>r5.txt extra
type r5.txt
nosuchzz 2>r6.txt
type r6.txt
nosuchzz 2>&1 >r7.txt
echo --
type r7.txt
echo ---
nosuchzz >r8.txt 2>&1
type r8.txt
echo to stderr 1>&2
echo to stderr2 >&2
echo nul >nul
echo nul2 2>nul
(echo b1
echo b2)>r9.txt
type r9.txt
echo in>in.txt
set /p line=<in.txt
echo line=[%line%]
set /p l2=<nofile.txt
echo el=%errorlevel%
echo x >"spaced name.txt"
type "spaced name.txt"
echo y > r10.txt & echo z >> r10.txt
type r10.txt
echo 3x 3>r11.txt
type r11.txt
echo d3 3>r12.txt 1>&3
type r12.txt
echo a2>r13.txt
type r13.txt
echo a 2>r14.txt
type r14.txt
echo "q>q"
echo q^>q
echo to C:\nodir\x.txt >C:\nodirzz\x.txt
echo el=%errorlevel%
type nofile.txt
echo el=%errorlevel%
type nofile.txt 2>nul
echo el=%errorlevel%
echo dup>r15.txt>r16.txt
type r15.txt
type r16.txt
echo <in.txt
echo after echo in
type <in.txt
echo pipe| set /p pv=
echo pv=[%pv%]
echo ab>r17.txt
type r17.txt r1.txt
echo el=%errorlevel%
