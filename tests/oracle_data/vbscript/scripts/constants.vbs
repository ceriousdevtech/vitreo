' Which constant names exist, and their subtypes.
Dim names
names = Array("vbCr", "vbLf", "vbCrLf", "vbNewLine", "vbNullChar", "vbNullString", "vbTab", "vbVerticalTab", "vbFormFeed", "vbBack", _
  "vbBinaryCompare", "vbTextCompare", "vbDatabaseCompare", "vbSunday", "vbSaturday", "vbUseSystemDayOfWeek", "vbUseSystem", _
  "vbFirstJan1", "vbFirstFourDays", "vbFirstFullWeek", "vbGeneralDate", "vbLongDate", "vbShortDate", "vbLongTime", "vbShortTime", _
  "vbOKOnly", "vbOKCancel", "vbAbortRetryIgnore", "vbYesNoCancel", "vbYesNo", "vbRetryCancel", "vbCritical", "vbQuestion", _
  "vbExclamation", "vbInformation", "vbDefaultButton1", "vbDefaultButton2", "vbDefaultButton3", "vbDefaultButton4", _
  "vbApplicationModal", "vbSystemModal", "vbMsgBoxHelpButton", "vbMsgBoxSetForeground", "vbMsgBoxRight", "vbMsgBoxRtlReading", _
  "vbOK", "vbCancel", "vbAbort", "vbRetry", "vbIgnore", "vbYes", "vbNo", "vbEmpty", "vbNull", "vbInteger", "vbLong", "vbSingle", _
  "vbDouble", "vbCurrency", "vbDate", "vbString", "vbObject", "vbError", "vbBoolean", "vbVariant", "vbDataObject", "vbDecimal", _
  "vbByte", "vbArray", "vbBlack", "vbRed", "vbGreen", "vbYellow", "vbBlue", "vbMagenta", "vbCyan", "vbWhite", "vbUseDefault", _
  "vbTrue", "vbFalse", "vbObjectError", "vbUnknown", "vbLongLong")
For Each n In names
  WScript.Echo n & " " & TypeName(Eval(n)) & " [" & Eval(n) & "]"
Next
WScript.Echo TypeName(Err), ScriptEngineBuildVersion, TypeName(ScriptEngineMajorVersion)
WScript.Echo TypeName(GetRef("Foo"))
Sub Foo() : End Sub
