@echo off
rem Builds target\vmx-launcher\vmx-loader.dll (injected into vmware-vmx by the launcher's import-table rewrite;
rem its DllMain thread loads reims_vgpu_c.dll + reims_vmx.dll and calls reims_vmx_start). Beside vmx-launcher.exe.
rem (ASCII only here: cmd reads this file in the OEM code page.)
setlocal
call "C:\Program Files\Microsoft Visual Studio\18\Enterprise\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
set SRC=%~dp0
set OUT=%~dp0..\..\target\vmx-launcher
if not exist "%OUT%" mkdir "%OUT%"
cl /nologo /utf-8 /std:c++17 /W4 /WX /O2 /MT /EHsc /LD /DUNICODE /D_UNICODE "%SRC%loader.cpp" /Fo"%OUT%\loader.obj" /Fe"%OUT%\vmx-loader.dll" /link /DEF:"%SRC%vmx-loader.def" || exit /b 1
