' Rnd / Randomize sequences.
WScript.Echo Rnd(-1), Rnd, Rnd, Rnd
WScript.Echo Rnd(-2), Rnd, Rnd(-0.5), Rnd, Rnd(-1E10), Rnd(-1.5)
x = Rnd(-1) : Randomize 0 : WScript.Echo Rnd, Rnd
x = Rnd(-1) : Randomize 1 : WScript.Echo Rnd, Rnd
x = Rnd(-1) : Randomize 2 : WScript.Echo Rnd
x = Rnd(-1) : Randomize -1 : WScript.Echo Rnd
x = Rnd(-1) : Randomize 0.5 : WScript.Echo Rnd
x = Rnd(-1) : Randomize 123456789 : WScript.Echo Rnd
x = Rnd(-1) : Randomize 65536 : WScript.Echo Rnd
x = Rnd(-1) : Randomize 1E100 : WScript.Echo Rnd
x = Rnd(-1) : Randomize 1 : Randomize 1 : WScript.Echo Rnd
x = Rnd(-1) : WScript.Echo Rnd(5), Rnd(0), Rnd(1)
For i = 1 To 5 : s = s & " " & Rnd(-i) : Next : WScript.Echo s
