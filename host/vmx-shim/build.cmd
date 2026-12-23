@echo off
rem Builds target\vmx-shim\wtsapi32.dll (the re-export shim) with MSVC.
rem (ASCII only here: cmd reads this file in the OEM code page.)
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set SRC=%~dp0
set OUT=%~dp0..\..\target\vmx-shim
if not exist "%OUT%" mkdir "%OUT%"
cl /nologo /utf-8 /std:c++17 /W4 /WX /O2 /MT /EHsc /LD /DUNICODE /D_UNICODE "%SRC%shim.cpp" /Fo"%OUT%\shim.obj" /Fe"%OUT%\wtsapi32.dll" || exit /b 1
