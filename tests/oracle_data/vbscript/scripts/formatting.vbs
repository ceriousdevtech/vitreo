' FormatNumber / FormatCurrency / FormatPercent.
Sub V(expr)
  On Error Resume Next
  Dim r
  r = Eval(expr)
  If Err.Number <> 0 Then
    WScript.Echo expr & " -> error " & Err.Number & " " & Err.Description
  Else
    WScript.Echo expr & " -> " & TypeName(r) & " [" & r & "]"
  End If
End Sub
V "FormatNumber(1234567.891)"
V "FormatNumber(1234567.891, 0)"
V "FormatNumber(1234567.895, 2)"
V "FormatNumber(0.5, 0)"
V "FormatNumber(1.5, 0)"
V "FormatNumber(2.5, 0)"
V "FormatNumber(-0.25, 1)"
V "FormatNumber(0.25, 2, False)"
V "FormatNumber(0.25, 2, True)"
V "FormatNumber(-5, 2, , True)"
V "FormatNumber(-5, 2, , False)"
V "FormatNumber(1234, 2, , , False)"
V "FormatNumber(1234, 2, , , True)"
V "FormatNumber(1234, -1)"
V "FormatNumber(""1234.5"")"
V "FormatNumber(Null)"
V "FormatNumber(""abc"")"
V "FormatNumber(1E20)"
V "FormatNumber(1, 30)"
V "FormatCurrency(1234.5)"
V "FormatCurrency(-1234.5)"
V "FormatCurrency(1234.5, 0)"
V "FormatCurrency(0.5, , False)"
V "FormatPercent(0.1234)"
V "FormatPercent(0.1234, 1)"
V "FormatPercent(-0.5, 0)"
V "FormatPercent(12)"
V "CStr(1234567.891)"
V "CStr(0.000001)"
V "CStr(1E-5)"
V "CStr(123456789012345.6)"
V "CStr(1.23456789012345E+16)"
V "CStr(-1E-300)"
V "CStr(CSng(123456.7))"
V "CStr(CSng(1234567.8))"
V "CStr(CSng(12345678))"
V "CStr(CSng(0.0001234))"
V "CStr(CCur(922337203685477.5807))"
V "CStr(CCur(-0.0001))"
V "1.5 & """""
V "100 & """""
V "Hex(&H80000000)"
