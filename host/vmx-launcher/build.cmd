@echo off
rem Builds target\vmx-launcher\vmx-launcher.exe with MSVC: GUI subsystem like vmware-vmx.exe, so no console window.
rem (ASCII only here: cmd reads this file in the OEM code page.)
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set SRC=%~dp0
set OUT=%~dp0..\..\target\vmx-launcher
if not exist "%OUT%" mkdir "%OUT%"
cl /nologo /utf-8 /std:c++17 /W4 /WX /O2 /MT /EHsc /DUNICODE /D_UNICODE "%SRC%vmx_launcher.cpp" /Fo"%OUT%\vmx_launcher.obj" /Fe"%OUT%\vmx-launcher.exe" /link /SUBSYSTEM:WINDOWS /ENTRY:wmainCRTStartup || exit /b 1
