@echo off
setlocal
if /i "%~1"=="test" goto compiler
if not defined ALIAS_LOCATION set "ALIAS_LOCATION=%ProgramFiles%\Autodesk\AliasAutoStudio2027.1"
if not exist "%ALIAS_LOCATION%\ODS\Common\include\AlToolPickBox.h" goto alias_sdk_error
if not exist "%ALIAS_LOCATION%\lib\libAliasCore.lib" goto alias_sdk_error

:compiler
if defined VSCMD_ARG_TGT_ARCH goto check_arch
set "ALIAS_VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%ALIAS_VSWHERE%" for /f "usebackq delims=" %%V in (`"%ALIAS_VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "ALIAS_VS_PATH=%%V"
if not defined ALIAS_VS_PATH goto compiler_error
if not exist "%ALIAS_VS_PATH%\VC\Auxiliary\Build\vcvars64.bat" goto compiler_error
call "%ALIAS_VS_PATH%\VC\Auxiliary\Build\vcvars64.bat"
if errorlevel 1 exit /b 1

:check_arch
if /i not "%VSCMD_ARG_TGT_ARCH%"=="x64" goto compiler_error
if not exist "%~dp0build" mkdir "%~dp0build"
pushd "%~dp0build" || exit /b 1
if /i "%~1"=="test" goto geometry_test
cl /nologo /std:c++17 /EHsc /MD /O2 /fp:precise /utf-8 /W4 /DWIN32_LEAN_AND_MEAN /DNOMINMAX ^
    /external:I "%ALIAS_LOCATION%\ODS\Common\include" /external:W0 ^
    /LD "%~dp0src\alias_scene.cpp" "%~dp0src\alias_plugin.cpp" "%~dp0src\convert.cpp" ^
    "%~dp0src\curves.cpp" "%~dp0src\geometry.cpp" "%~dp0src\solver.cpp" "%~dp0src\review.cpp" ^
    "%~dp0src\preview_ink.cpp" ^
    /link /OUT:alias_subd_reverse_0.6.1.plugin /INCREMENTAL:NO "%ALIAS_LOCATION%\lib\libAliasCore.lib" user32.lib gdi32.lib gdiplus.lib
goto exit_build

:geometry_test
if not exist geometry-tests mkdir geometry-tests
cl /nologo /std:c++17 /EHsc /MD /O2 /fp:precise /utf-8 /W4 /Fogeometry-tests\ /I "%~dp0src" ^
    "%~dp0tests\geometry_check.cpp" "%~dp0src\curves.cpp" "%~dp0src\geometry.cpp" "%~dp0src\solver.cpp" ^
    /FeGeometryTest.exe
if errorlevel 1 goto exit_build
GeometryTest.exe

:exit_build
set "ALIAS_BUILD_RESULT=%errorlevel%"
popd
exit /b %ALIAS_BUILD_RESULT%

:alias_sdk_error
echo Set ALIAS_LOCATION to the Alias 2027.1 installation containing the OpenAlias SDK.
exit /b 1

:compiler_error
echo Run this script from an x64 Native Tools Command Prompt for Visual Studio.
exit /b 1
