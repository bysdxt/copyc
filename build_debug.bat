@echo off
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul
if errorlevel 1 (
  echo Failed to initialize VS 2022 x64 environment.
  exit /b 1
)
set OUT=%~dp0temp\build\debug
if not exist "%OUT%\" mkdir "%OUT%"
if not exist "%OUT%\" (
  echo Failed to create output directory: "%OUT%"
  exit /b 1
)
cl /nologo /W4 /Od /Zi /GS- /Fd:"%OUT%\vc.pdb" /Fe:"%OUT%\copyc.exe" /Fo:"%OUT%\\" "%~dp0copyc.c" /link /DEBUG /NODEFAULTLIB /ENTRY:wWinMainCRTStartup /SUBSYSTEM:CONSOLE /STACK:33554432 kernel32.lib shell32.lib
exit /b %errorlevel%
