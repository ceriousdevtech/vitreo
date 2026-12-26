' Default number-to-string conversion thresholds (Double and Single).
For k = 1 To 30
  WScript.Echo k, CStr(10 ^ -k), CStr(1.5 * 10 ^ -k), CStr(1.23456789 * 10 ^ -k), CStr(10 ^ k), CStr(1.5 * 10 ^ k), CStr(CSng(10 ^ -k)), CStr(CSng(1.5 * 10 ^ k))
Next
WScript.Echo CStr(1.23456789012345E-5), CStr(123456789012345E-20), CStr(0.1234567890123456789)
WScript.Echo CStr(999999999999999), CStr(9999999999999995), CStr(0.99999999999999999), CStr(1 - 1E-15)
x = 3
WScript.Echo -x ^ 2, -(x) ^ 2, 2 * -x, 2 ^ -x, - - x, -x * -x, Not 1 = 2, Not 1 + 1
WScript.Echo 5 = 5 = True, 1 < 2 < 3, 3 > 2 > 1
WScript.Echo CStr(CSng(3.4E+38)), CStr(CSng(1.401298E-45)), CStr(CSng(0.1)), CStr(CSng(123456789))
WScript.Echo CDbl(CSng(0.1)), CSng(0.1) + 0, CSng(0.1) * 1
WScript.Echo 0.1 * 3, 1E15 + 0.3, 2^53, 2^53 + 1
