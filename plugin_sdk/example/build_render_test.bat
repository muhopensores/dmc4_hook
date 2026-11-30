@echo off
rem Builds render_test.dll (32-bit, release): checks api->render (plugin API version 9).
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars32.bat" >nul 2>&1
if errorlevel 1 call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars32.bat" >nul 2>&1
cd /d %~dp0
if not exist build mkdir build
cl /nologo /LD /O2 /MT /EHsc /std:c++20 /W3 /I..\include render_test.cpp d3d9.lib /Fobuild\ /Febuild\render_test.dll
echo build exit %errorlevel%
