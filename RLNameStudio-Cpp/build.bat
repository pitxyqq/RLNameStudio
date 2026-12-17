@echo off
setlocal
set "ROOT=%~dp0"
if "%ROOT:~-1%"=="\" set "ROOT=%ROOT:~0,-1%"
set "BUILD_DIR=%ROOT%\build"
if "%VCPKG_ROOT%"=="" (
  echo ERROR: VCPKG_ROOT is not set.
  echo Install vcpkg, then set VCPKG_ROOT to its folder.
  echo Example: setx VCPKG_ROOT C:\dev\vcpkg
  goto :fail
)
set "CMAKE_EXE="
where cmake >nul 2>&1
if not errorlevel 1 set "CMAKE_EXE=cmake"
if defined CMAKE_EXE goto :cmake_ready
for %%V in (17 18) do for %%E in (BuildTools Community Enterprise Professional) do if exist "%ProgramFiles%\Microsoft Visual Studio\%%V\%%E\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" set "CMAKE_EXE=%ProgramFiles%\Microsoft Visual Studio\%%V\%%E\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe"
if not defined CMAKE_EXE goto :cmake_missing
:cmake_ready
echo.
echo Preparing the embedded Microsoft WebView2 installer...
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%ROOT%\prepare-runtime.ps1" -Destination "%BUILD_DIR%\WebView2Setup.exe"
if errorlevel 1 goto :fail
set "GENERATOR=Visual Studio 17 2022"
"%CMAKE_EXE%" --help | findstr /C:"Visual Studio 18 2026" >nul
if not errorlevel 1 set "GENERATOR=Visual Studio 18 2026"
"%CMAKE_EXE%" -S "%ROOT%" -B "%BUILD_DIR%" -G "%GENERATOR%" -A x64 -DCMAKE_TOOLCHAIN_FILE="%VCPKG_ROOT%\scripts\buildsystems\vcpkg.cmake" -DVCPKG_TARGET_TRIPLET=x64-windows-static
if errorlevel 1 goto :fail
"%CMAKE_EXE%" --build "%BUILD_DIR%" --config Release --parallel
if errorlevel 1 goto :fail
echo.
echo Updating the optional portable ZIP...
powershell.exe -NoProfile -ExecutionPolicy Bypass -File "%ROOT%\package.ps1"
if errorlevel 1 goto :fail
echo.
echo BUILD SUCCESSFUL
echo PORTABLE EXE: %BUILD_DIR%\Release\RLNameStudio.exe
echo PORTABLE ZIP: %ROOT%\dist\RLNameStudio-Portable.zip
exit /b 0
:cmake_missing
echo ERROR: CMake was not found. Install Visual Studio with C++ Desktop development tools and CMake.
goto :fail
:fail
echo.
echo BUILD FAILED. Copy the complete error output for troubleshooting.
exit /b 1
