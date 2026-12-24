@echo off
setlocal EnableExtensions
set "ROOT=%~dp0"
set "DEVCMD="

rem --- Locate Visual Studio C++ build tools (Build Tools / Community / Pro / Enterprise) ---
for %%D in (
  "%ProgramFiles(x86)%\Microsoft Visual Studio\18\BuildTools"
  "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\BuildTools"
  "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\Community"
  "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\Professional"
  "%ProgramFiles(x86)%\Microsoft Visual Studio\2022\Enterprise"
  "%ProgramFiles%\Microsoft Visual Studio\18\BuildTools"
  "%ProgramFiles%\Microsoft Visual Studio\2022\BuildTools"
  "%ProgramFiles%\Microsoft Visual Studio\2022\Community"
) do (
  if not defined DEVCMD if exist "%%~D\Common7\Tools\VsDevCmd.bat" set "DEVCMD=%%~D\Common7\Tools\VsDevCmd.bat"
)
if not defined DEVCMD (
  for /f "usebackq delims=" %%I in (`powershell -NoProfile -ExecutionPolicy Bypass -Command "$roots = @((Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio'), (Join-Path $env:ProgramFiles 'Microsoft Visual Studio')); Get-ChildItem $roots -Directory -ErrorAction SilentlyContinue | Get-ChildItem -Directory -ErrorAction SilentlyContinue | ForEach-Object { $p = Join-Path $_.FullName 'Common7\Tools\VsDevCmd.bat'; if (Test-Path -LiteralPath $p) { $p } } | Select-Object -First 1"`) do set "DEVCMD=%%I"
)
if not defined DEVCMD (
  echo [WindowTools] Visual Studio C++ build tools were not found.
  echo            Install "Desktop development with C++", or edit this script with your VsDevCmd.bat path.
  exit /b 1
)

call "%DEVCMD%" -arch=amd64 -no_logo >nul
if errorlevel 1 exit /b 1

pushd "%ROOT%"
if not exist bin mkdir bin

pushd src
rc.exe /nologo /c 65001 /fo ..\bin\WindowTools.res WindowTools.rc
if errorlevel 1 goto :fail
cl.exe /nologo /utf-8 /std:c++17 /O2 /EHsc /MT /W4 ^
  /DUNICODE /D_UNICODE /Fo:..\bin\ /Fe:..\bin\WindowTools.exe ^
  WindowTools.cpp ..\bin\WindowTools.res ^
  /link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib shell32.lib advapi32.lib comctl32.lib dwmapi.lib gdiplus.lib ole32.lib uuid.lib
if errorlevel 1 goto :fail
popd
popd
echo [WindowTools] Built %ROOT%bin\WindowTools.exe
exit /b 0

:fail
popd
popd
echo [WindowTools] Build failed.
exit /b 1
