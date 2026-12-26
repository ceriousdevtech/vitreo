' Result types of the arithmetic operators.
Sub T(label, v)
  WScript.Echo label & " = " & TypeName(v) & " " & v
End Sub
Dim b, i, l, s, d, c, dt, bo, st, em, nu
b = CByte(200) : i = CInt(30000) : l = CLng(2000000000) : s = CSng(1.5) : d = CDbl(2.5)
c = CCur(3.25) : dt = #1/1/2000# : bo = True : st = "12" : em = Empty : nu = Null
T "b+b", b + b
T "b+1", b + CByte(1)
T "i+i", i + i
T "i+1", i + 1
T "l+l", l + l
T "l+1", l + 1
T "s+s", s + s
T "s+i", s + i
T "s+l", s + l
T "d+s", d + s
T "c+c", c + c
T "c+d", c + d
T "c+i", c + i
T "dt+1", dt + 1
T "dt+dt", dt + dt
T "dt-dt", dt - dt
T "dt+0.5", dt + 0.5
T "bo+bo", bo + bo
T "bo+1", bo + 1
T "st+1", st + 1
T "st+st", st + st
T "st+1.5", st + 1.5
T "em+em", em + em
T "em+1", em + 1
T "em+st", em + st
T "nu+1", nu + 1
T "i*i", i * i
T "l*l", l * l
T "b*b", b * b
T "i/i", i / i
T "s/s", s / s
T "c/c", c / c
T "i\i", i \ 7
T "l\i", l \ 7
T "d\i", d \ 1
T "b\b", b \ CByte(3)
T "s mod", s Mod 1
T "c mod", c Mod 2
T "i^2", i ^ 2
T "-b", -b
T "-i", -CInt(-32768)
T "-l", -l
T "-bo", -bo
T "-em", -em
T "-st", -st
T "-dt", -dt
T "i-i", i - i
T "b-b", b - CByte(201)
T "st&st", st & st
T "1&2", 1 & 2
T "nu&1", nu & 1
T "nu&nu", nu & nu
T "em&em", em & em
T "bo&1", bo & 1
T "dt&", dt & ""
T "not i", Not i
T "not b", Not b
T "not bo", Not bo
T "not em", Not em
T "not nu", Not nu
T "not st", Not "1"
T "not d", Not 2.5
T "i and l", i And l
T "b and b", b And CByte(15)
T "bo and bo", bo And True
T "bo and i", bo And 5
T "nu and f", nu And False
T "nu and t", nu And True
T "nu or t", nu Or True
T "nu or f", nu Or False
T "xor", 5 Xor 3
T "eqv", 5 Eqv 3
T "imp", 5 Imp 3
T "bo eqv", True Eqv False
T "imp nu", Null Imp True
T "imp nu2", False Imp Null
T "st and", "3" And 5
T "d and", 2.5 And 7
