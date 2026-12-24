@echo off
rem Builds target\vmx-launcher\vmx-launcher.exe with MSVC: GUI subsystem like vmware-vmx.exe, so no console window.
rem Dynamic CRT (/MD), the same CRT DLLs vmware-vmx.exe imports. Links upstream Detours (..\vmx-common\detours.cmd)
rem for DetourCreateProcessWithDllsW, which adds vmx-loader.dll to vmware-vmx's import table at creation.
rem (ASCII only here: cmd reads this file in the OEM code page.)
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set SRC=%~dp0
set OUT=%~dp0..\..\target\vmx-launcher
set DET=%~dp0..\..\Detours\src
set DETLIB=%~dp0..\..\target\detours\detours.lib
call "%SRC%..\vmx-common\detours.cmd" || exit /b 1
if not exist "%OUT%" mkdir "%OUT%"
cl /nologo /utf-8 /std:c++17 /W4 /WX /O2 /MD /EHsc /DUNICODE /D_UNICODE /I"%DET%" "%SRC%vmx_launcher.cpp" /Fo"%OUT%\vmx_launcher.obj" /Fe"%OUT%\vmx-launcher.exe" /link /SUBSYSTEM:WINDOWS /ENTRY:wmainCRTStartup "%DETLIB%" || exit /b 1
