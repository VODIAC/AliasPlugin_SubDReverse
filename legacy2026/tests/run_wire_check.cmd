@echo off
setlocal
if "%~2"=="" (
    echo Usage: run_wire_check ^<file.wire^> ^<source DAG name^> 1>&2
    exit /b 2
)
if /i not "%VSCMD_ARG_TGT_ARCH%"=="x64" (
    echo Run from an x64 Native Tools Command Prompt for Visual Studio. 1>&2
    exit /b 2
)
if not defined ALIAS_2026_LOCATION set "ALIAS_2026_LOCATION=%ProgramFiles%\Autodesk\AliasAutoStudio2026.1"
if not exist "%ALIAS_2026_LOCATION%\lib\libalias_api.lib" (
    echo Autodesk OpenModel is missing under ALIAS_2026_LOCATION. 1>&2
    exit /b 2
)
set "ALIAS_WIRE_INPUT=%~f1"
set "ALIAS_WIRE_TARGET=%~2"
set "ALIAS_WIRE_SRC=%~dp0..\..\src"
set "ALIAS_WIRE_BUILD=%~dp0..\build\wire_check"
if not exist "%ALIAS_WIRE_BUILD%" mkdir "%ALIAS_WIRE_BUILD%"
pushd "%ALIAS_WIRE_BUILD%" || exit /b 1
cl /nologo /std:c++17 /EHsc /MD /O2 /Gy /fp:precise /utf-8 /W4 /DNOMINMAX ^
    /I "%ALIAS_WIRE_SRC%" /external:I "%ALIAS_2026_LOCATION%\ODS\Common\include" /external:W0 ^
    "%~dp0wire_check.cpp" "%~dp0..\legacy_scene.cpp" "%ALIAS_WIRE_SRC%\convert.cpp" ^
    "%ALIAS_WIRE_SRC%\curves.cpp" "%ALIAS_WIRE_SRC%\geometry.cpp" ^
    "%ALIAS_WIRE_SRC%\solver.cpp" "%ALIAS_WIRE_SRC%\review.cpp" ^
    /link /OUT:wire_check.exe /OPT:REF "%ALIAS_2026_LOCATION%\lib\libalias_api.lib" 1>&2
if errorlevel 1 (
    popd
    exit /b 1
)
set "PATH=%ALIAS_2026_LOCATION%\bin;%PATH%"
wire_check.exe "%ALIAS_WIRE_INPUT%" "%ALIAS_WIRE_TARGET%"
set "ALIAS_WIRE_RESULT=%errorlevel%"
popd
exit /b %ALIAS_WIRE_RESULT%
