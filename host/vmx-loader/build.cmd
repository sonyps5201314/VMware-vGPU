@echo off
rem Builds target\vmx-launcher\vmx-loader.dll beside vmx-launcher.exe: injected into vmware-vmx by the launcher's
rem DetourCreateProcessWithDllsW; its DllMain hooks vmx's entry point (Detours), and the hook loads reims_vgpu_c.dll
rem + reims_vmx.dll and calls reims_vmx_start before any vmx code runs. Dynamic CRT (/MD) like vmware-vmx.exe.
rem (ASCII only here: cmd reads this file in the OEM code page.)
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set SRC=%~dp0
set OUT=%~dp0..\..\target\vmx-launcher
set DET=%~dp0..\..\Detours\src
set DETLIB=%~dp0..\..\target\detours\detours.lib
call "%SRC%..\vmx-common\detours.cmd" || exit /b 1
if not exist "%OUT%" mkdir "%OUT%"
cl /nologo /utf-8 /std:c++17 /W4 /WX /O2 /MD /EHsc /LD /DUNICODE /D_UNICODE /I"%DET%" "%SRC%loader.cpp" /Fo"%OUT%\loader.obj" /Fe"%OUT%\vmx-loader.dll" /link /DEF:"%SRC%vmx-loader.def" "%DETLIB%" || exit /b 1
