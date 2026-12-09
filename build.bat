@echo off
for /f "usebackq tokens=*" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set VSDIR=%%i
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat"
rc /nologo version.rc
cl /O2 /MT /D_CRT_SECURE_NO_WARNINGS patcher.c miniz.c version.res /Fe:GGAU.exe /link /OPT:REF /OPT:ICF /MANIFESTUAC:"level='asInvoker' uiAccess='false'"
del *.obj *.res 2>nul
pause