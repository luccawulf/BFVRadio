@echo off
rem Minimal 32-bit static libopus for MSVC, built by globbing the sources.
rem No autotools, no cmake -- opus is designed to tolerate this.
setlocal enabledelayedexpansion

set VS=C:\Program Files\Microsoft Visual Studio\18\Community
call "%VS%\VC\Auxiliary\Build\vcvars32.bat" >nul || exit /b 1

cd /d "%~dp0\opus-1.5.2"
if not exist obj mkdir obj

rem USE_ALLOCA because MSVC has no VLAs, and without it opus falls back to a
rem non-thread-safe pseudo-stack. OPUS_BUILD is required for the public headers.
set DEFS=/DOPUS_BUILD /DUSE_ALLOCA /DHAVE_LRINTF=0 /D_CRT_SECURE_NO_WARNINGS
set INCS=/Iinclude /Icelt /Isilk /Isilk\float /I.

set SRCS=
for %%f in (celt\*.c)      do if /I not "%%~nf"=="opus_custom_demo" set SRCS=!SRCS! %%f
for %%f in (silk\*.c)      do set SRCS=!SRCS! %%f
for %%f in (silk\float\*.c) do set SRCS=!SRCS! %%f
for %%f in (src\*.c) do (
    if /I not "%%~nf"=="opus_demo" if /I not "%%~nf"=="repacketizer_demo" if /I not "%%~nf"=="opus_compare" set SRCS=!SRCS! %%f
)

echo Compiling libopus...
cl /nologo /c /MT /O2 /W0 %DEFS% %INCS% /Fo:obj\ %SRCS% > opus_build.log 2>&1
if errorlevel 1 (
    echo COMPILE FAILED -- tail of opus_build.log:
    powershell -NoProfile -Command "Get-Content opus_build.log -Tail 25"
    exit /b 1
)

lib /nologo /OUT:opus32.lib obj\*.obj >> opus_build.log 2>&1
if errorlevel 1 ( echo LIB FAILED & exit /b 1 )

for %%A in (opus32.lib) do echo Built opus32.lib  %%~zA bytes
endlocal
