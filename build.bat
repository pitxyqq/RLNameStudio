@echo off
setlocal
set "ROOT=%~dp0"
if "%ROOT:~-1%"=="\" set "ROOT=%ROOT:~0,-1%"
set "PROJECT=%ROOT%\RLNameStudio-Cpp"

if not exist "%PROJECT%\build.bat" (
  echo ERROR: Project build script not found:
  echo %PROJECT%\build.bat
  pause
  exit /b 1
)

if not defined VCPKG_ROOT if exist "%LOCALAPPDATA%\RLNameStudio-vcpkg\scripts\buildsystems\vcpkg.cmake" (
  set "VCPKG_ROOT=%LOCALAPPDATA%\RLNameStudio-vcpkg"
)

call "%PROJECT%\build.bat"
if errorlevel 1 (
  echo.
  echo BUILD FAILED. See the error above.
  pause
  exit /b 1
)

echo.
echo Finished. Use this executable:
echo %PROJECT%\build\Release\RLNameStudio.exe
pause
exit /b 0
