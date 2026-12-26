' RegExp, Matches, SubMatches.
Set re = New RegExp
WScript.Echo TypeName(re), re.Pattern = "", re.IgnoreCase, re.Global, re.MultiLine
re.Pattern = "(\w+)@(\w+)\.com"
WScript.Echo re.Test("mail bob@example.com now"), re.Test("none")
Set ms = re.Execute("a@b.com c@d.com")
WScript.Echo TypeName(ms), ms.Count
For Each m In ms
  WScript.Echo TypeName(m), m.Value, m.FirstIndex, m.Length, m.SubMatches.Count, m.SubMatches(0), m.SubMatches(1), TypeName(m.SubMatches)
Next
re.Global = True
Set ms = re.Execute("a@b.com c@d.com")
WScript.Echo ms.Count, ms(1).Value, ms.Item(0).SubMatches.Item(1), ms(1)
WScript.Echo re.Replace("a@b.com c@d.com", "$2 at $1")
WScript.Echo re.Replace("a@b.com", "[$0] [$&] [$$] [$3] [$`] [$']")
re.Global = False
WScript.Echo re.Replace("x a@b.com c@d.com", "Z")
re.Pattern = "^abc$"
re.MultiLine = True
re.Global = True
WScript.Echo re.Execute("abc" & vbLf & "abc" & vbCrLf & "abc").Count
re.MultiLine = False
WScript.Echo re.Execute("abc" & vbLf & "abc").Count
re.Pattern = "hello"
re.IgnoreCase = True
WScript.Echo re.Test("HeLLo")
re.Pattern = "a(b)?c"
Set m = re.Execute("ac")(0)
WScript.Echo "[" & m.SubMatches(0) & "]", IsEmpty(m.SubMatches(0)), TypeName(m.SubMatches(0))
re.Pattern = "\d{2,3}"
WScript.Echo re.Replace("1 12 123 1234", "#")
re.Pattern = "(a|b)+"
WScript.Echo re.Execute("xxababyy")(0).Value
re.Pattern = "a*?b"
WScript.Echo re.Execute("aaab")(0).Value
re.Pattern = "[^a-c]+"
WScript.Echo re.Replace("abcxyzabc", "-")
re.Pattern = "\bfoo\b"
WScript.Echo re.Test("a foo b"), re.Test("afoob")
re.Pattern = "(?:x)(y)"
WScript.Echo re.Execute("xy")(0).SubMatches(0)
re.Pattern = "a(?=b)"
WScript.Echo re.Replace("ab ac", "Q")
re.Pattern = "a(?!b)"
WScript.Echo re.Replace("ab ac", "Q")
re.Pattern = "\s+"
WScript.Echo re.Replace("a   b" & vbTab & "c", "_")
re.Pattern = "(\d+)-(\d+)"
WScript.Echo re.Replace("10-20", "$2-$1")
re.Pattern = ""
WScript.Echo re.Execute("abc").Count, re.Replace("abc", "-")
re.Pattern = "x*"
WScript.Echo re.Execute("abc").Count, re.Replace("abc", "-")
re.Pattern = "\u0041\x42\103"
WScript.Echo re.Test("ABC")
re.Pattern = "[\d\.]+"
WScript.Echo re.Execute("v1.2.3")(0)
re.Pattern = "(a)(b)(c)(d)(e)(f)(g)(h)(i)(j)"
WScript.Echo re.Replace("abcdefghij", "$10|$1")
re.Pattern = "(\w)\1"
WScript.Echo re.Replace("aabbcd", "<$1>")
re.Pattern = "."
WScript.Echo re.Execute("a" & vbLf & "b").Count
On Error Resume Next
re.Pattern = "(unclosed"
WScript.Echo re.Test("x")
WScript.Echo "bad pattern:", Err.Number, Err.Description, Err.Source
Err.Clear
re.Pattern = "a{2,1}"
WScript.Echo re.Test("aa")
WScript.Echo "bad quant:", Err.Number, Err.Description
Err.Clear
Set ms = re.Execute("x")
WScript.Echo Err.Number
x = ms(5)
WScript.Echo "index:", Err.Number, Err.Description
