' Control flow.
For i = 1 To 3 : WScript.Echo "for", i : Next
For i = 3 To 1 Step -1 : WScript.Echo "down", i : Next
For i = 1 To 2 Step 0.5 : WScript.Echo "half", i : Next
For i = 5 To 1 : WScript.Echo "never" : Next
WScript.Echo "after", i
n = 3
For i = 1 To n
  n = 1
  WScript.Echo "bound fixed", i
Next
For i = 1 To 10
  If i = 3 Then Exit For
Next
WScript.Echo "exit for at", i
i = 0
Do While i < 3
  i = i + 1
Loop
WScript.Echo "do while", i
Do
  i = i - 1
Loop Until i <= 0
WScript.Echo "loop until", i
Do Until i >= 2
  i = i + 1
Loop
WScript.Echo "do until", i
Do
  i = i + 1
  If i > 5 Then Exit Do
Loop
WScript.Echo "exit do", i
While i > 0
  i = i - 2
Wend
WScript.Echo "wend", i
x = 5
If x > 3 Then WScript.Echo "single then"
If x > 9 Then WScript.Echo "no" Else WScript.Echo "single else"
If x = 1 Then
  WScript.Echo "one"
ElseIf x = 5 Then
  WScript.Echo "five"
Else
  WScript.Echo "other"
End If
If x Then WScript.Echo "numeric true"
If "True" Then WScript.Echo "string true"
If Empty Then WScript.Echo "x" Else WScript.Echo "empty false"
If Null Then WScript.Echo "x" Else WScript.Echo "null false"
If x > 3 Then WScript.Echo "a" : WScript.Echo "b"
Function Sel(v)
  Select Case v
    Case 1
      Sel = "one"
    Case 2, 3
      Sel = "two-three"
    Case "a"
      Sel = "letter a"
    Case Else
      Sel = "else"
  End Select
End Function
WScript.Echo Sel(1), Sel(3), Sel("a"), Sel(5), Sel(101), Sel(50), Sel("1"), Sel(Null), Sel(Empty)
Select Case True
  Case x > 10 : WScript.Echo "gt10"
  Case x > 4 : WScript.Echo "gt4"
End Select
Select Case "b"
  Case "a", "b" : WScript.Echo "ab"
End Select
For i = 1 To 3
  For j = 1 To 3
    If j = 2 Then Exit For
    WScript.Echo "nested", i, j
  Next
Next
Do : Loop While False
WScript.Echo "done"
