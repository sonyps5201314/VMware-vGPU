@echo off
rem Builds target\detours\detours.lib from upstream Microsoft Detours (Detours\ at the repo root, git-ignored;
rem cloned here on first use, pinned to the commit below) with the dynamic CRT (/MD), the same CRT DLLs
rem vmware-vmx.exe itself imports. Called by the vmx-launcher / vmx-loader / vmx-shim build.cmd after vcvars64.
rem Delete target\detours to force a rebuild.
rem (ASCII only here: cmd reads this file in the OEM code page.)
setlocal
set DROOT=%~dp0..\..\Detours
set DSRC=%DROOT%\src
set DOUT=%~dp0..\..\target\detours
set DCOMMIT=8ec477064c39a260fb6d9916c3e602168e63c0a4
if not exist "%DSRC%\detours.h" (
	git clone https://github.com/microsoft/Detours.git "%DROOT%" || exit /b 1
	git -C "%DROOT%" checkout --quiet %DCOMMIT% || exit /b 1
)
if exist "%DOUT%\detours.lib" exit /b 0
if not exist "%DOUT%" mkdir "%DOUT%"
rem Upstream src\Makefile flags, with /MD /O2 in place of /MT /Zl /Od. Only the native x64 parts are needed
rem (the disol*.cpp files are offline disassemblers for other architectures).
cl /nologo /W4 /WX /we4777 /we4800 /O2 /MD /Gy /Gm- /c /DWIN32_LEAN_AND_MEAN /D_WIN32_WINNT=0x501 /Fo"%DOUT%\\" "%DSRC%\detours.cpp" "%DSRC%\modules.cpp" "%DSRC%\disasm.cpp" "%DSRC%\image.cpp" "%DSRC%\creatwth.cpp" || exit /b 1
lib /nologo /out:"%DOUT%\detours.lib" "%DOUT%\detours.obj" "%DOUT%\modules.obj" "%DOUT%\disasm.obj" "%DOUT%\image.obj" "%DOUT%\creatwth.obj" || exit /b 1
