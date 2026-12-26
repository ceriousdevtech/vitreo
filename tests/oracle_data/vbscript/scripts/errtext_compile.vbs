' Descriptions Err.Raise reports for the compilation-error numbers.
On Error Resume Next
For c = 1000 To 1060
  Err.Clear
  Err.Raise c
  WScript.Echo c & ": [" & Err.Description & "] [" & Err.Source & "]"
Next
For c = 4000 To 4010
  Err.Clear
  Err.Raise c
  WScript.Echo c & ": [" & Err.Description & "]"
Next
For c = 5000 To 5021
  Err.Clear
  Err.Raise c
  WScript.Echo c & ": [" & Err.Description & "]"
Next
For c = 32766 To 32770
  Err.Clear
  Err.Raise c
  WScript.Echo c & ": [" & Err.Description & "]"
Next
For Each c In Array(-2147024894, -2147024891, -2147221005, -2147467259, -2147467262, -2147352573, -2147352570, -2147352571, -2147352567, &H800A0035, &H800A01AD, &H80040154, &H800A802B)
  Err.Clear
  Err.Raise c
  WScript.Echo c & ": " & Err.Number & " [" & Err.Description & "] [" & Err.Source & "]"
Next
