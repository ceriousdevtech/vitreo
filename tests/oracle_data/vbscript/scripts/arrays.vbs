' Arrays: Dim, ReDim, Preserve, Erase, bounds, value copy semantics.
Dim a(3), b(), m(2, 3)
WScript.Echo LBound(a), UBound(a), TypeName(a), VarType(a)
a(0) = 1 : a(3) = "x"
WScript.Echo a(0), a(3), IsEmpty(a(1))
m(1, 2) = 5
WScript.Echo UBound(m), UBound(m, 1), UBound(m, 2), m(1, 2), LBound(m, 2)
ReDim b(2)
b(0) = "p" : b(2) = "q"
ReDim Preserve b(4)
WScript.Echo UBound(b), b(0), b(2), IsEmpty(b(4))
ReDim Preserve b(1)
WScript.Echo UBound(b), b(0)
ReDim b(1, 1)
b(1, 1) = 9
ReDim Preserve b(1, 3)
WScript.Echo UBound(b, 2), b(1, 1)
Dim c
c = Array(1, 2, 3)
Dim d
d = c
d(0) = 99
WScript.Echo c(0), d(0)
Sub Mutate(arr)
  arr(1) = "m"
End Sub
Mutate c
WScript.Echo c(1)
Sub MutateV(ByVal arr)
  arr(2) = "v"
End Sub
MutateV c
WScript.Echo c(2)
Erase a
WScript.Echo UBound(a), IsEmpty(a(0))
Erase b
On Error Resume Next
WScript.Echo UBound(b)
WScript.Echo "ubound erased:", Err.Number, Err.Description
Err.Clear
x = a(4)
WScript.Echo "out of range:", Err.Number, Err.Description
Err.Clear
ReDim Preserve m(3, 3)
WScript.Echo "preserve first dim:", Err.Number, Err.Description
Err.Clear
Dim f(2)
ReDim f(3)
WScript.Echo "redim fixed:", Err.Number, Err.Description
Err.Clear
y = UBound(5)
WScript.Echo "ubound scalar:", Err.Number, Err.Description
Err.Clear
y = UBound(c, 2)
WScript.Echo "ubound dim:", Err.Number, Err.Description
Err.Clear
e = Array()
WScript.Echo "empty array:", UBound(e), LBound(e)
z = c(1, 1)
WScript.Echo "wrong dims:", Err.Number, Err.Description
Err.Clear
c("1") = "s"
WScript.Echo "string index:", c(1), Err.Number
c(1.6) = "r"
WScript.Echo "real index:", c(2), Err.Number
Err.Clear
n = Null
c(n) = 1
WScript.Echo "null index:", Err.Number, Err.Description
Err.Clear
ReDim g(-1)
WScript.Echo "redim -1:", Err.Number, UBound(g)
Err.Clear
ReDim h(2)
h(0) = Array(1, 2)
WScript.Echo h(0)(1)
h(0)(1) = 7
WScript.Echo h(0)(1)
Dim nest
nest = Array(Array("a", "b"), Array("c"))
WScript.Echo nest(1)(0), UBound(nest(0))
For Each el In Array(1, "two", 3.5)
  WScript.Echo "each:", el
Next
For Each el In m
  cnt = cnt + 1
Next
WScript.Echo "2d count:", cnt
k = Array(1, 2, 3)
For Each el In k
  el = el * 10
Next
WScript.Echo Join(k, ",")
WScript.Echo IsArray(k), IsArray(Empty), TypeName(k(0))
Dim big(1, 2, 3)
WScript.Echo UBound(big, 3)
ReDim q(2)
q(2) = 1
ReDim q(5)
WScript.Echo IsEmpty(q(2)), UBound(q)
