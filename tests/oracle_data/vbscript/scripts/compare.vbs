' Comparison rules: variables, literals, mixed types.
Dim s5, n5, e, nu, sa, sb
s5 = "5" : n5 = 5 : e = Empty : nu = Null : sa = "abc" : sb = "ABC"
Sub C(label, v)
  WScript.Echo label & " " & TypeName(v) & " " & v
End Sub
C "s5=n5", s5 = n5
C "s5=5", s5 = 5
C "5=s5", 5 = s5
C """5""=5", "5" = 5
C """5""=n5", "5" = n5
C "s5>n5", s5 > n5
C "s5<n5", s5 < n5
C "s5>4", s5 > 4
C """10"">9", "10" > 9
C """10"">""9""", "10" > "9"
C "e=0", e = 0
C "e=""""", e = ""
C "e=e", e = e
C "e<1", e < 1
C "nu=nu", nu = nu
C "nu=1", nu = 1
C "sa=sb", sa = sb
C "sa<sb", sa < sb
C "sa>sb", sa > sb
C "1<>2", 1 <> 2
C "1.5=1.5", 1.5 = 1.5
C "True=-1", True = -1
C "True=1", True = 1
C "#date#=n", #1/1/2000# = 36526
C "date>n", #1/1/2000# > 1
C "cur=dbl", CCur(1.5) = 1.5
C "sng=dbl", CSng(0.1) = 0.1
C "s5=""5.0""", s5 = "5.0"
C "n5=""5.0""", n5 = "5.0"
C "a<=a", "a" <= "a"
C "a>=b", "a" >= "b"
C "b=s", True = "True"
C "bv=s", (1=1) = "True"
Dim o1, o2
Set o1 = New RegExp : Set o2 = o1
C "o1 is o2", o1 Is o2
C "o1 is nothing", o1 Is Nothing
C "nothing is nothing", Nothing Is Nothing
WScript.Echo StrComp("a", "B"), StrComp("a", "B", 1), StrComp("b", "a"), StrComp("a", "a"), StrComp(Null, "a")
WScript.Echo StrComp("abc", "ABC", vbTextCompare), StrComp("abc", "ABC", vbBinaryCompare), StrComp("10", 9)
WScript.Echo "a" < "B", "a" < "b", "Z" < "a", "" < "a", "ab" < "abc"
On Error Resume Next
C "o1=1", o1 = 1
WScript.Echo Err.Number, Err.Description
Err.Clear
C "sa=1", sa = 1
WScript.Echo Err.Number
