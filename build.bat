@echo off
setlocal
cd /d "%~dp0"
set "VSW=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`"%VSW%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VS=%%i"
if not defined VS echo Visual C++ not found & exit /b 1
call "%VS%\VC\Auxiliary\Build\vcvarsall.bat" x64_x86 >nul || exit /b 1
if not exist build mkdir build
set "CF=/nologo /utf-8 /std:c++17 /O2 /W4 /EHsc /MT /DUNICODE /D_UNICODE /DNOMINMAX /D_WIN32_WINNT=0x0601 /Fobuild\"
rc /nologo /fo build\ExportTree.res src\ExportTree.rc || exit /b 1
cl %CF% /LD src\plugin.cpp src\exporter.cpp build\ExportTree.res /Febuild\ExportTree.dll /link /DEF:src\ExportTree.def user32.lib ole32.lib shell32.lib comctl32.lib || exit /b 1
if /i "%~1"=="test" (
  cl %CF% test\exptest.cpp src\exporter.cpp /Febuild\exptest.exe /link user32.lib || exit /b 1
  cl %CF% /UUNICODE /U_UNICODE test\fakehost.cpp /Febuild\fakehost.exe /link user32.lib /EXPORT:BKA_RegisterCommand=_BKA_RegisterCommand@12 /EXPORT:BKA_GetDataFolder=_BKA_GetDataFolder@0 /EXPORT:BKA_GetCurrentFolder=_BKA_GetCurrentFolder@0 /EXPORT:BKA_GetFolderDisplayName=_BKA_GetFolderDisplayName@4 || exit /b 1
)
echo Build OK: build\ExportTree.dll
