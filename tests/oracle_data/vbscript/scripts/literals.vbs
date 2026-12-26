' Literal typing and default string conversion of numbers.
Sub P(v)
  WScript.Echo TypeName(v) & " " & VarType(v) & " [" & v & "]"
End Sub
P 0
P 32767
P 32768
P -32768
P -32769
P 2147483647
P 2147483648
P -2147483648
P 1.5
P 1E3
P 1.0
P .5
P 5.
P &H0
P &H7FFF
P &H8000
P &HFFFF
P &H10000
P &H7FFFFFFF
P &HFFFFFFFF
P &O17
P &17
P &HFF&
P 1E15
P 1E16
P 123456789012345
P 1234567890123456
P 0.1
P 1/3
P 2/3
P -1.5E-7
P 1.5E-5
P 0.0001
P 0.00001
P 1E+300 * 10
P 3.14159265358979
P 100000000000000000000
P 1.79769313486231E+308
P 4.94065645841247E-324
P True
P False
P Empty
P Null
P "str"
P ""
P #1/2/2003#
P #1/2/2003 1:02:03 PM#
P #13:04:05#
P #12/30/1899#
P #2003-01-02#
P #January 2, 2003#
P CSng(1/3)
P CSng(16777217)
P CSng(1E20)
P CCur(1/3)
P CCur(12.5)
P CCur(-0.00005)
P CByte(255)
P CDbl("1e-10")
WScript.Echo -2^2, 2^-1, 2^0.5, (-8)^3, 0^0, (-8)^-1
On Error Resume Next
x = (-8)^(1/3)
WScript.Echo "neg pow:", Err.Number
Err.Clear
x = 0^-1
WScript.Echo "zero neg pow:", Err.Number
Err.Clear
On Error Goto 0
WScript.Echo 7 \ 2, -7 \ 2, 7 Mod 3, -7 Mod 3, 7 Mod -3, 7.5 Mod 2, 6.5 \ 2, 7.5 \ 2
WScript.Echo 1 + 2 * 3 - 4 / 2, 2 ^ 3 ^ 2, -3 ^ 2, 10 - 2 - 3, 100 / 10 / 5
WScript.Echo "a" & 1 + 2, 1 & 2 + 3
