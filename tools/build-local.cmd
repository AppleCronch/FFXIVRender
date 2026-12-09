@echo off
rem Local build: configure, build every target that can link (-k 0), then run CTest.
rem Finds Visual Studio with vswhere. NGX SDK: set NGX_SDK_DIR, or use .cache\ngx-sdk,
rem or %LOCALAPPDATA%\HookshotBuilder\ngx-sdk\include when present.
setlocal EnableDelayedExpansion
set "ROOT=%~dp0.."
set "BUILD=%ROOT%\build"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
 echo vswhere.exe not found. Install Visual Studio with the Desktop C++ workload.
 exit /b 1
)
set "VSDIR="
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (
 echo No Visual Studio installation with the x64 C++ tools was found.
 exit /b 1
)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul
set "PATH=%VSDIR%\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin;%VSDIR%\Common7\IDE\CommonExtensions\Microsoft\CMake\Ninja;%PATH%"

if not defined NGX_SDK_DIR if exist "%ROOT%\.cache\ngx-sdk\nvsdk_ngx.h" set "NGX_SDK_DIR=%ROOT%\.cache\ngx-sdk"
if not defined NGX_SDK_DIR if exist "%LOCALAPPDATA%\HookshotBuilder\ngx-sdk\include\nvsdk_ngx.h" set "NGX_SDK_DIR=%LOCALAPPDATA%\HookshotBuilder\ngx-sdk\include"
if not defined NGX_SDK_DIR (
 echo Set NGX_SDK_DIR to the licensed NVIDIA NGX SDK include folder.
 exit /b 1
)
set "NGX_SDK_DIR=%NGX_SDK_DIR:\=/%"
echo NGX SDK: %NGX_SDK_DIR%

if not exist "%BUILD%" mkdir "%BUILD%"
set "LOG=%BUILD%\build-local.log"

echo.
echo == Configure ==
cmake -S "%ROOT%" -B "%BUILD%" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DNGX_SDK_DIR="%NGX_SDK_DIR%"
if errorlevel 1 (
 echo Configure failed.
 exit /b 1
)

echo.
echo == Build (all targets, continuing past failures) ==
cmake --build "%BUILD%" -- -k 0 > "%LOG%" 2>&1
set "BUILD_RC=!errorlevel!"
findstr /b "FAILED:" "%LOG%"
if "!BUILD_RC!"=="0" (
 echo Build succeeded.
) else (
 echo Build finished with errors. Full log: %LOG%
)

echo.
echo == CTest ==
set "TEMP=%BUILD%\test-temp"
set "TMP=%BUILD%\test-temp"
if not exist "%TEMP%" mkdir "%TEMP%"
ctest --test-dir "%BUILD%" --output-on-failure
set "TEST_RC=!errorlevel!"

if "!BUILD_RC!"=="0" if "!TEST_RC!"=="0" cmake -E touch "%BUILD%\tests-passed.stamp"

echo.
if not "!BUILD_RC!"=="0" (
 echo Result: build errors ^(exit !BUILD_RC!^), tests exit !TEST_RC!.
 exit /b 1
)
if not "!TEST_RC!"=="0" (
 echo Result: build OK, tests failed ^(exit !TEST_RC!^).
 exit /b 1
)
echo Result: build and tests passed.
exit /b 0
