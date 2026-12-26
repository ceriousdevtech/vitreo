' Sub/Function, ByRef/ByVal, recursion, Exit, return values.
Function Fact(n)
  If n <= 1 Then
    Fact = 1
  Else
    Fact = n * Fact(n - 1)
  End If
End Function
WScript.Echo Fact(10), TypeName(Fact(10)), Fact(20), TypeName(Fact(20))
Sub Inc(x)
  x = x + 1
End Sub
Sub IncV(ByVal x)
  x = x + 1
End Sub
Sub IncR(ByRef x)
  x = x + 1
End Sub
a = 1
Inc a : WScript.Echo "byref default", a
IncV a : WScript.Echo "byval", a
IncR a : WScript.Echo "byref", a
Inc (a) : WScript.Echo "paren", a
Call Inc(a) : WScript.Echo "call", a
Call Inc((a)) : WScript.Echo "call paren", a
Dim arr(2) : arr(0) = 1
Inc arr(0) : WScript.Echo "array elem", arr(0)
Function Twice(x)
  x = x * 2
  Twice = x
End Function
b = 3
c = Twice(b) : WScript.Echo "func byref", b, c
c = Twice((b)) : WScript.Echo "func paren", b, c
Function NoRet()
End Function
WScript.Echo "noret", TypeName(NoRet()), IsEmpty(NoRet)
Function EarlyExit(v)
  EarlyExit = "start"
  If v Then Exit Function
  EarlyExit = "end"
End Function
WScript.Echo EarlyExit(True), EarlyExit(False)
Sub S2(p, q)
  WScript.Echo "s2", p, q
End Sub
S2 1, 2
Call S2(3, 4)
Function Missing(p, q)
  Missing = TypeName(q) & " " & VarType(q)
End Function
Dim gv
gv = "global"
Sub Shadow()
  Dim gv
  gv = "local"
  WScript.Echo "shadow", gv
End Sub
Shadow
WScript.Echo "global still", gv
Sub Implicit()
  newvar = 5
End Sub
Implicit
WScript.Echo "implicit is", IsEmpty(newvar)
Sub SetGlobal()
  gv = "changed"
End Sub
SetGlobal
WScript.Echo gv
Function RetObj()
  Set RetObj = New RegExp
End Function
Set ro = RetObj()
WScript.Echo TypeName(ro)
Function RetArr()
  RetArr = Array(1, 2)
End Function
WScript.Echo RetArr()(1), UBound(RetArr)
Sub ExitSub()
  WScript.Echo "in"
  Exit Sub
  WScript.Echo "never"
End Sub
ExitSub
Function Recur(n)
  If n = 0 Then Recur = 0 : Exit Function
  Recur = 1 + Recur(n - 1)
End Function
WScript.Echo Recur(100)
x = 10
Function UsesFnName()
  UsesFnName = 1
  UsesFnName = UsesFnName + 1
End Function
WScript.Echo UsesFnName()
Sub Mutual(n)
  If n > 0 Then Mutual2 n - 1
End Sub
Sub Mutual2(n)
  WScript.Echo "mutual", n
  Mutual n
End Sub
Mutual 3
Dim q : q = 5
Sub RefToConstLiteral(v)
  v = 99
End Sub
RefToConstLiteral 5
RefToConstLiteral q + 0
WScript.Echo q
Function F1(ByRef v) : v = "f1" : F1 = "r" : End Function
Dim w : w = "orig"
WScript.Echo F1(w), w
w = "orig"
z = F1(w) & w
WScript.Echo z
On Error Resume Next
Fact 1, 2
WScript.Echo "too many args:", Err.Number, Err.Description
Err.Clear
r = Fact()
WScript.Echo "too few args:", Err.Number, Err.Description
Err.Clear
Call NotDefined()
WScript.Echo "undefined sub:", Err.Number, Err.Description
Err.Clear
