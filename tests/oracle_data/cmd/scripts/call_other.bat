@echo off
(echo @echo off
echo echo child [%%1]
echo exit /b 4)>child1.bat
(echo @echo off
echo echo child2 running
echo set from_child=yes)>child2.bat
(echo @echo off
echo echo chained
echo exit /b 6)>child3.cmd
call child1.bat x
echo el=%errorlevel%
call child2.bat
echo from_child=[%from_child%]
call child3
echo el=%errorlevel%
cmd /c child1.bat y
echo el=%errorlevel%
child3.cmd
echo never printed
