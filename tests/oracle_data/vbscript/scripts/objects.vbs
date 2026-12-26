' Scripting.Dictionary, collections, For Each over IEnumVARIANT.
Set d = CreateObject("Scripting.Dictionary")
WScript.Echo TypeName(d), d.Count, d.CompareMode
d.Add "a", 1
d.Add "b", "two"
d("c") = 3.5
d.Item("d") = Empty
WScript.Echo d.Count, d("a"), d.Item("b"), d.Exists("c"), d.Exists("z"), d.Count
WScript.Echo d("missing"), d.Count, d.Exists("missing")
k = d.Keys
WScript.Echo TypeName(k), UBound(k), Join(k, ",")
For Each key In d
  WScript.Echo "key", key
Next
d.Remove "a"
WScript.Echo d.Count
d.Key("b") = "bb"
WScript.Echo d.Exists("bb"), d("bb")
d.Add 1, "int"
d.Add "1", "str"
WScript.Echo d(1), d("1"), d.Count
d.RemoveAll
WScript.Echo d.Count
Set d2 = CreateObject("Scripting.Dictionary")
d2.CompareMode = vbTextCompare
d2.Add "Key", 1
WScript.Echo d2.Exists("KEY")
Set d2("obj") = d
WScript.Echo TypeName(d2("obj"))
On Error Resume Next
d2.Add "key", 2
WScript.Echo "dup:", Err.Number, Err.Description, Err.Source
Err.Clear
d2.Remove "nope"
WScript.Echo "remove missing:", Err.Number, Err.Description
Err.Clear
d2.CompareMode = 0
WScript.Echo "comparemode nonempty:", Err.Number, Err.Description
Err.Clear
Set o = CreateObject("No.Such.Object")
WScript.Echo "bad progid:", Err.Number, Err.Description, Err.Source
Err.Clear
Set o = GetObject("", "No.Such")
WScript.Echo "getobject:", Err.Number
Err.Clear
Set fso = CreateObject("Scripting.FileSystemObject")
WScript.Echo TypeName(fso)
WScript.Echo fso.GetExtensionName("C:\a\b.txt"), fso.GetBaseName("C:\a\b.txt"), fso.GetFileName("C:\a\b.txt"), fso.GetParentFolderName("C:\a\b.txt")
WScript.Echo fso.BuildPath("C:\a", "b"), fso.BuildPath("C:\a\", "b"), fso.GetDriveName("C:\x"), fso.GetDriveName("\\srv\share\x")
WScript.Echo fso.FileExists("C:\Windows\System32\kernel32.dll"), fso.FolderExists("C:\Windows"), fso.FileExists("C:\nope.txt"), fso.DriveExists("C:")
p = fso.GetAbsolutePathName("x.txt")
WScript.Echo fso.GetFileName(p)
Set tf = fso.CreateTextFile("vbs_tmp.txt", True)
tf.WriteLine "line1"
tf.Write "part"
tf.WriteBlankLines 2
tf.WriteLine "last"
tf.Close
Set f = fso.GetFile("vbs_tmp.txt")
WScript.Echo f.Name, f.Size, TypeName(f), (f.Attributes And 1), TypeName(f.DateLastModified)
f.Attributes = f.Attributes Or 1
WScript.Echo (fso.GetFile("vbs_tmp.txt").Attributes And 1)
f.Attributes = f.Attributes Xor 1
WScript.Echo (fso.GetFile("vbs_tmp.txt").Attributes And 1)
Set ts = fso.OpenTextFile("vbs_tmp.txt", 1)
Do While Not ts.AtEndOfStream
  WScript.Echo ts.Line, "[" & ts.ReadLine & "]"
Loop
ts.Close
Set ts = fso.OpenTextFile("vbs_tmp.txt")
WScript.Echo "[" & ts.Read(3) & "]", ts.Column
WScript.Echo Len(ts.ReadAll)
ts.Close
Set ts = fso.OpenTextFile("vbs_tmp.txt", 8)
ts.Write "appended"
ts.Close
WScript.Echo fso.GetFile("vbs_tmp.txt").Size
fso.CopyFile "vbs_tmp.txt", "vbs_tmp2.txt"
WScript.Echo fso.FileExists("vbs_tmp2.txt")
fso.DeleteFile "vbs_tmp2.txt"
fso.DeleteFile "vbs_tmp.txt"
WScript.Echo fso.FileExists("vbs_tmp.txt")
fso.CreateFolder "vbs_dir"
WScript.Echo fso.FolderExists("vbs_dir"), fso.GetFolder("vbs_dir").Files.Count, fso.GetFolder("vbs_dir").SubFolders.Count
fso.CreateTextFile("vbs_dir\a.txt").Close
For Each fl In fso.GetFolder("vbs_dir").Files
  WScript.Echo "file", fl.Name
Next
fso.DeleteFolder "vbs_dir"
WScript.Echo fso.FolderExists("vbs_dir")
Set ff = fso.GetFile("C:\nope\nope.txt")
WScript.Echo "getfile missing:", Err.Number, Err.Description
Err.Clear
Set ts = fso.OpenTextFile("C:\nope\x.txt")
WScript.Echo "open missing:", Err.Number, Err.Description
Err.Clear
fso.CreateFolder "C:\Windows"
WScript.Echo "create existing:", Err.Number, Err.Description
Err.Clear
WScript.Echo fso.GetSpecialFolder(0) = fso.GetFolder("C:\Windows").Path, TypeName(fso.GetSpecialFolder(2))
