' Err object and On Error behaviour.
On Error Resume Next
x = 1 / 0
WScript.Echo Err.Number, Err.Description, Err.Source, Err.HelpFile, Err.HelpContext
Err.Clear
WScript.Echo Err.Number, "[" & Err.Description & "]", "[" & Err.Source & "]"
Err.Raise 5
WScript.Echo Err.Number, Err.Description, Err.Source
Err.Raise 1000
WScript.Echo Err.Number, Err.Description, Err.Source
Err.Raise vbObjectError + 1, "MySrc", "My desc"
WScript.Echo Err.Number, Err.Description, Err.Source
Err.Raise 13, , "custom mismatch"
WScript.Echo Err.Number, Err.Description, Err.Source
Err.Raise 70000
WScript.Echo Err.Number, Err.Description
Err.Clear
Err.Raise -1
WScript.Echo Err.Number, Err.Description
Err.Clear
Err.Raise 0
WScript.Echo "raise 0:", Err.Number, Err.Description
Err.Clear
Err.Number = 11
WScript.Echo Err.Number, "[" & Err.Description & "]"
Err.Description = "set desc"
WScript.Echo Err.Description
Err.Clear
Function Fails()
  Fails = "before"
  x = 1 / 0
  Fails = "after"
End Function
r = Fails()
WScript.Echo "fn resumed:", r, Err.Number
Err.Clear
Function FailsNoHandler()
  FailsNoHandler = "start"
  Dim y
  y = CInt("zz")
  FailsNoHandler = "end"
End Function
r = FailsNoHandler()
WScript.Echo "propagated:", "[" & r & "]", Err.Number
Err.Clear
Function OwnHandler()
  On Error Resume Next
  y = CInt("zz")
  OwnHandler = Err.Number
End Function
WScript.Echo "own handler:", OwnHandler(), Err.Number
Sub Clears()
  On Error Resume Next
  Err.Raise 7
End Sub
Clears
WScript.Echo "after sub with error:", Err.Number
Err.Clear
If CInt("q") = 1 Then
  WScript.Echo "if-body ran"
End If
WScript.Echo "if err", Err.Number
Err.Clear
For i = 1 To CInt("w")
  WScript.Echo "loop body", i
Next
WScript.Echo "for err", Err.Number
Err.Clear
WScript.Echo "echo arg err", CInt("e"), "after"
Err.Clear
On Error GoTo 0
WScript.Echo Err.Number
On Error Resume Next
Err.Raise 9
On Error GoTo 0
WScript.Echo "goto0 clears:", Err.Number
Dim codes
codes = Array(3, 5, 6, 7, 9, 10, 11, 13, 14, 17, 28, 35, 48, 51, 52, 53, 54, 55, 57, 58, 61, 62, 67, 68, 70, 71, 74, 75, 76, 91, 92, 94, 322, 424, 429, 430, 432, 438, 440, 445, 446, 447, 448, 449, 450, 451, 453, 455, 457, 458, 462, 481, 500, 501, 502, 503, 504, 505, 506, 507, 5016, 5017, 5018, 5019, 5020, 5021, 5022, 5023, 5024, 5025, 5026, 5027, 5028, 5029, 5030, 5031, 5032, 5033, 5034, 5035, 5036, 5037, 5038, 5039, 5040, 5041, 5042, 5043, 5044, 5045, 5046, 5047, 5048, 5049, 5050, 5051, 5052, 5053, 5054, 5055, 5056, 5057, 5058, 5059, 5060, 5061, 5062, 5063, 5064, 5065, 5066, 5067, 5068, 5069, 5070, 1, 2, 4, 8, 12, 15, 16, 18, 19, 20, 999, 32767, 65535)
On Error Resume Next
For Each c In codes
  Err.Clear
  Err.Raise c
  WScript.Echo c & ": " & Err.Number & " [" & Err.Description & "] [" & Err.Source & "]"
Next
