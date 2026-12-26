' Misc: Option-free implicit vars, Randomize/Rnd determinism, Me at global, line continuation, colons.
x = 1 + _
    2
WScript.Echo x
WScript.Echo "a" & _
  "b"
Randomize 1
r1 = Rnd
Randomize 1
r2 = Rnd
WScript.Echo r1 = r2, r1 >= 0, r1 < 1
WScript.Echo Rnd(-1) = Rnd(-1), Rnd(0) = Rnd(0)
v = Rnd(-5) : a1 = Rnd : a2 = Rnd
v = Rnd(-5) : b1 = Rnd : b2 = Rnd
WScript.Echo a1 = b1, a2 = b2, a1 <> a2
WScript.Echo Rnd(-1), Rnd, Rnd(0)
Randomize 5.5 : WScript.Echo Rnd
x = Rnd(-1) : Randomize 7 : WScript.Echo Rnd
WScript.Echo [x], [with space]
Dim [my var] : [my var] = 3 : WScript.Echo [my var]
REM a comment
WScript.Echo "rem ok" ' trailing
WScript.Echo "colon" : WScript.Echo "sep"
WScript.Echo TypeName(GetLocale())
WScript.Echo VarType(1) = vbInteger
Dim e1
WScript.Echo IsEmpty(e1), VarType(e1), TypeName(e1)
WScript.Echo TypeName(Me)
i = 5 : i = i + 1 : WScript.Echo i
WScript.Echo "nested ""quotes"" ok"
WScript.Echo LCase(TypeName(WScript))
