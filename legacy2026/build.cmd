@echo off
setlocal
if not defined ALIAS_2026_LOCATION set "ALIAS_2026_LOCATION=%ProgramFiles%\Autodesk\AliasAutoStudio2026.1"
if not exist "%ALIAS_2026_LOCATION%\ODS\Common\include\AlSubdiv.h" (
    echo Alias 2026.1 SDK headers missing under "%ALIAS_2026_LOCATION%".
    exit /b 1
)
if defined VSCMD_ARG_TGT_ARCH goto check_arch
set "ALIAS_VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%ALIAS_VSWHERE%" for /f "usebackq delims=" %%V in (`"%ALIAS_VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "ALIAS_VS_PATH=%%V"
if not defined ALIAS_VS_PATH set "ALIAS_VS_PATH=%ProgramFiles(x86)%\Microsoft Visual Studio\18\BuildTools"
if not exist "%ALIAS_VS_PATH%\VC\Auxiliary\Build\vcvars64.bat" (
    echo Run this script from an x64 Native Tools Command Prompt for Visual Studio.
    exit /b 1
)
call "%ALIAS_VS_PATH%\VC\Auxiliary\Build\vcvars64.bat"
if errorlevel 1 exit /b 1

:check_arch
if /i not "%VSCMD_ARG_TGT_ARCH%"=="x64" (
    echo The Alias plugin requires an x64 MSVC environment.
    exit /b 1
)
if not exist "%~dp0build" mkdir "%~dp0build"
set "ALIAS_REVERSE_SRC=%~dp0..\src"
pushd "%~dp0build"
cl /nologo /std:c++17 /EHsc /MD /O2 /fp:precise /utf-8 /W4 /DNOMINMAX ^
    /external:I "%ALIAS_2026_LOCATION%\ODS\Common\include" /external:W0 /I "%ALIAS_REVERSE_SRC%" ^
    /LD "%~dp0legacy_plugin.cpp" "%~dp0legacy_scene.cpp" "%ALIAS_REVERSE_SRC%\convert.cpp" ^
    "%ALIAS_REVERSE_SRC%\curves.cpp" "%ALIAS_REVERSE_SRC%\geometry.cpp" ^
    "%ALIAS_REVERSE_SRC%\solver.cpp" "%ALIAS_REVERSE_SRC%\review.cpp" ^
    /link /OUT:alias_subd_reverse_0.6.1.plugin /INCREMENTAL:NO "%ALIAS_2026_LOCATION%\lib\libAliasCore.lib"
set "ALIAS_BUILD_RESULT=%errorlevel%"
popd
exit /b %ALIAS_BUILD_RESULT%
