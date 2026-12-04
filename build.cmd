@echo off
setlocal
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`call "%%VSWHERE%%" -latest -products * -property installationPath`) do set "VS=%%i"
call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul || exit /b 1
cd /d "%~dp0"
cl /nologo /O1 /Os /GS- /W4 /c windrag.c || exit /b 1
link /nologo /ENTRY:start /SUBSYSTEM:WINDOWS /NODEFAULTLIB /OPT:REF /OPT:ICF /MANIFEST:NO ^
     windrag.obj kernel32.lib user32.lib /OUT:windrag.exe || exit /b 1
del windrag.obj
