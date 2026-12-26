' Classes: fields, properties, default members, Me, Initialize/Terminate.
Class Counter
  Private m_count
  Public Name
  Private Sub Class_Initialize()
    m_count = 0
    Name = "ctr"
    WScript.Echo "init"
  End Sub
  Private Sub Class_Terminate()
    WScript.Echo "terminate " & Name
  End Sub
  Public Sub Add(n)
    m_count = m_count + n
  End Sub
  Public Property Get Count()
    Count = m_count
  End Property
  Public Property Let Count(v)
    m_count = v
  End Property
  Public Function Twice()
    Twice = Me.Count * 2
  End Function
  Function Hidden()
    Hidden = "public by default"
  End Function
End Class
Set c = New Counter
c.Add 5
c.Add 2
WScript.Echo c.Count, c.Twice(), c.Name, c.Hidden
c.Count = 10
WScript.Echo c.Count
c.Name = "renamed"
WScript.Echo TypeName(c), VarType(c), IsObject(c)
Set c = Nothing
WScript.Echo "after nothing"
Class Holder
  Private m_obj
  Public Property Set Obj(o)
    Set m_obj = o
  End Property
  Public Property Get Obj()
    Set Obj = m_obj
  End Property
  Public Default Property Get Value()
    Value = "default!"
  End Property
End Class
Set h = New Holder
Set h.Obj = New Counter
h.Obj.Name = "inner"
WScript.Echo h.Obj.Name
WScript.Echo h, "" & h
x = h
WScript.Echo x
Set h = Nothing
Class WithParams
  Private m(3)
  Public Property Get Item(i)
    Item = m(i)
  End Property
  Public Property Let Item(i, v)
    m(i) = v
  End Property
End Class
Set w = New WithParams
w.Item(2) = "two"
WScript.Echo w.Item(2)
Class Chain
  Public Nxt
  Public Val
  Public Function SetNext(v)
    Set Nxt = New Chain
    Nxt.Val = v
    Set SetNext = Nxt
  End Function
End Class
Set ch = New Chain
ch.Val = 1
ch.SetNext(2).SetNext 3
WScript.Echo ch.Val, ch.Nxt.Val, ch.Nxt.Nxt.Val
Class Fn
  Public Default Function Run(a, b)
    Run = a + b
  End Function
End Class
Set f = New Fn
WScript.Echo f(2, 3), f.Run(4, 5)
On Error Resume Next
Set p = New Counter
p.Missing
WScript.Echo "missing member:", Err.Number, Err.Description
Err.Clear
WScript.Echo p.m_count
WScript.Echo "private member:", Err.Number, Err.Description
Err.Clear
v = p
WScript.Echo "no default:", Err.Number, Err.Description
Err.Clear
Set q = Nothing
q.Add 1
WScript.Echo "nothing call:", Err.Number, Err.Description
Err.Clear
z = 5
z.Foo
WScript.Echo "not object:", Err.Number, Err.Description
Err.Clear
Set z = 5
WScript.Echo "set non-object:", Err.Number, Err.Description
Err.Clear
Set p = Nothing
WScript.Echo "end"
