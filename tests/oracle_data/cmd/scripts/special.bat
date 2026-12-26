@echo off
echo a & echo b
echo c && echo d
nosuchzz 2>nul && echo e
nosuchzz 2>nul || echo f
echo g || echo h
echo i & nosuchzz 2>nul & echo j
(echo k) & (echo l)
((echo m) & echo n)
(
echo o
) & echo p
echo q&&echo r||echo s
nosuchzz 2>nul||echo t&&echo u
(nosuchzz 2>nul) || echo v
echo w ( x ) y
echo (z)
if 1==1 (echo aa) & echo bb
echo cc;dd,ee=ff
;echo semicolon
,echo comma
=echo eq
	echo tab
@ echo atspace
(echo ")") & echo gg
echo %%%%
echo ^%%^%%
echo ^"hh & echo ii"
echo "jj" & echo "kk & ll"
echo ^^"mm & echo nn"
