@echo off
rem Kitsas Windows build: Qt 6 MSVC + Visual Studio + jom
rem Usage: kaanna-msvc.bat [release^|debug]
rem Override paths with environment variables QTDIR, VCVARS and OPENJPEG_DIR.

setlocal
set CONFIG=%1
if "%CONFIG%"=="" set CONFIG=release

if "%QTDIR%"=="" set QTDIR=C:\Qt\6.12.1\msvc2022_64
if "%VCVARS%"=="" set VCVARS=C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat
set JOM=C:\Qt\Tools\QtCreator\bin\jom\jom.exe

call "%VCVARS%"
if errorlevel 1 exit /b 1
set PATH=%QTDIR%\bin;%PATH%

set ROOT=%~dp0
set BUILD_DIR=%ROOT%build-msvc-%CONFIG%
if not exist "%BUILD_DIR%" mkdir "%BUILD_DIR%"
cd /d "%BUILD_DIR%"
if errorlevel 1 exit /b 1

qmake "%ROOT%kitsas\kitsas.pro" "CONFIG+=%CONFIG%"
if errorlevel 1 exit /b 1
"%JOM%" /J %NUMBER_OF_PROCESSORS%
if errorlevel 1 exit /b 1

echo.
echo Build ready: %BUILD_DIR%
endlocal
