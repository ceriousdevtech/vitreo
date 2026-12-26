' Execute, ExecuteGlobal, Eval, GetRef, With, Const.
Const PI = 3.14, NAME = "n"
WScript.Echo PI, NAME, TypeName(PI)
x = 10
WScript.Echo Eval("x * 2"), Eval("x = 10"), TypeName(Eval("1=1"))
Execute "y = x + 1"
WScript.Echo y
Execute "Function Dyn(a) : Dyn = a * 3 : End Function"
WScript.Echo Dyn(2)
ExecuteGlobal "Dim gz : gz = 42"
WScript.Echo gz
Sub InSub()
  Dim loc
  loc = 5
  Execute "loc = loc + 1"
  WScript.Echo "execute local", loc
  ExecuteGlobal "gz2 = 7"
  Execute "newinsub = 3"
End Sub
InSub
WScript.Echo gz2, IsEmpty(newinsub)
Function Adder(a, b)
  Adder = a + b
End Function
Set f = GetRef("Adder")
WScript.Echo TypeName(f), f(2, 3)
Sub Hello()
  WScript.Echo "hello called"
End Sub
Set g = GetRef("Hello")
g
Call g()
Class Pt
  Public X, Y
End Class
Set p = New Pt
With p
  .X = 1
  .Y = 2
  WScript.Echo .X + .Y
End With
WScript.Echo p.X
Dim arr(1)
Set arr(0) = New Pt
With arr(0)
  .X = "w"
End With
WScript.Echo arr(0).X
With New Pt
  .X = 5
  WScript.Echo "with new", .X
End With
Execute "WScript.Echo ""a"" : WScript.Echo ""b"""
Execute "If x = 10 Then" & vbCrLf & "WScript.Echo ""multi""" & vbCrLf & "End If"
WScript.Echo Eval("Adder(1, 1)")
On Error Resume Next
Eval("1 +")
WScript.Echo "eval syntax:", Err.Number, Err.Description, Err.Source
Err.Clear
Execute "x = "
WScript.Echo "execute syntax:", Err.Number, Err.Description
Err.Clear
Set h = GetRef("NoSuch")
WScript.Echo "getref missing:", Err.Number, Err.Description
Err.Clear
PI = 4
WScript.Echo "const assign:", Err.Number, Err.Description, PI
Err.Clear
WScript.Echo ScriptEngine, ScriptEngineMajorVersion, ScriptEngineMinorVersion
WScript.Echo TypeName(ScriptEngineBuildVersion)
WScript.Echo Eval("Empty"), Eval("""s""")
WScript.Echo vbCr = Chr(13), vbLf = Chr(10), vbTab = Chr(9), vbVerticalTab = Chr(11), vbFormFeed = Chr(12), vbBack = Chr(8)
WScript.Echo vbObjectError, vbUseDefault, vbTrue, vbFalse, vbGeneralDate, vbLongTime, vbFirstFourDays, vbUseSystemDayOfWeek
WScript.Echo vbBlack, vbRed, vbGreen, vbYellow, vbBlue, vbMagenta, vbCyan, vbWhite
WScript.Echo vbOKOnly, vbOKCancel, vbAbortRetryIgnore, vbYesNoCancel, vbYesNo, vbRetryCancel, vbCritical, vbQuestion, vbExclamation, vbInformation, vbDefaultButton1, vbDefaultButton2, vbDefaultButton3, vbDefaultButton4, vbApplicationModal, vbSystemModal
WScript.Echo vbOK, vbCancel, vbAbort, vbRetry, vbIgnore, vbYes, vbNo
WScript.Echo vbEmpty, vbNull, vbInteger, vbLong, vbSingle, vbDouble, vbCurrency, vbDate, vbString, vbObject, vbError, vbBoolean, vbVariant, vbDataObject, vbDecimal, vbByte, vbArray
WScript.Echo RGB(1, 2, 3), RGB(255, 255, 255), RGB(300, 0, 0)
