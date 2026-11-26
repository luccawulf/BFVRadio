@echo off
rem Builds both radios from one source tree:
rem
rem   build\BF42Radio.dll  -- Battlefield 1942,  Direct3D 8
rem   build\BFVRadio.dll   -- Battlefield Vietnam, Direct3D 9
rem
rem Everything except the graphics backend, the hook layer's vtable indices and
rem a handful of per-game defaults is shared, so the two differ by about 15% of
rem the code. Each game gets its own object directory -- the shared sources are
rem compiled twice because the per-game defines reach into them, and silently
rem reusing an object built with the wrong define is exactly the kind of bug
rem that only shows up in the other game.
rem
rem Both must be 32-bit: BF1942.exe and BfVietnam.exe are x86.
setlocal

set VS=C:\Program Files\Microsoft Visual Studio\18\Community
if not exist "%VS%\VC\Auxiliary\Build\vcvars32.bat" (
    echo ERROR: vcvars32.bat not found under "%VS%".
    echo Edit build.bat and point VS at your Visual Studio install.
    exit /b 1
)

call "%VS%\VC\Auxiliary\Build\vcvars32.bat" >nul
if errorlevel 1 exit /b 1

cd /d "%~dp0"
if not exist build mkdir build

rem libopus, for streaming to listeners who do not hold the song. Vendored
rem prebuilt because it never changes; third_party\opus\build_opus.bat fetches
rem the source and rebuilds it from scratch if you want to verify that.
if not exist third_party\opus\opus32.lib (
    echo ERROR: third_party\opus\opus32.lib is missing.
    echo Run third_party\opus\build_opus.bat to fetch and build libopus.
    exit /b 1
)

rem miniaudio is vendored third-party C with no per-game defines, so it is built
rem once and linked into both DLLs. Its warnings are not ours to fix, so it gets
rem its own translation unit at /W0 rather than dragging the whole build down.
if not exist build\ma_impl.obj (
    cl /nologo /c /MT /O2 /W0 /I third_party /Fo:build\ /Fd:build\ src\ma_impl.c
    if errorlevel 1 (
        echo.
        echo MINIAUDIO BUILD FAILED
        exit /b 1
    )
)

call :buildgame BF42Radio gfx_d3d8 BFR_GAME_BF1942 || exit /b 1
call :buildgame BFVRadio  gfx_d3d9 BFR_GAME_BFV    || exit /b 1

rem The test host drives the BF1942 DLL; the shared code it exercises is the
rem same in both, and only that one is guaranteed to have a live entity chain.
cl /nologo /MT /O2 /W3 /EHsc /I src /I third_party /Fe:build\test_host.exe /Fo:build\ /Fd:build\ ^
   test\test_host.cpp /link /MACHINE:X86 /OUT:build\test_host.exe
if errorlevel 1 (
    echo.
    echo TEST HOST BUILD FAILED
    exit /b 1
)

rem The relays. Portable C -- on the server it is just `make` -- but building
rem them here too keeps them honest and lets the tests talk to one. Same source
rem twice, exactly like the DLLs: bf42radiod for BF1942, bfvradiod for Vietnam.
cl /nologo /MT /O2 /W3 /Fe:build\bf42radiod.exe /Fo:build\bf42radiod. /Fd:build\ ^
   daemon\bfradiod.c /link /OUT:build\bf42radiod.exe ws2_32.lib
if errorlevel 1 (
    echo.
    echo DAEMON BUILD FAILED
    exit /b 1
)

cl /nologo /MT /O2 /W3 /D BFR_DAEMON_BFV /Fe:build\bfvradiod.exe /Fo:build\bfvradiod. /Fd:build\ ^
   daemon\bfradiod.c /link /OUT:build\bfvradiod.exe ws2_32.lib
if errorlevel 1 (
    echo.
    echo BFV DAEMON BUILD FAILED
    exit /b 1
)

rem Stage the runtime layout next to the DLL: the radio resolves Music\ and the
rem .ini relative to its own module path, so build\ doubles as the deploy folder
rem and as the working dir for test_host.exe.
if not exist build\Music mkdir build\Music
if not exist build\BF42Radio.ini copy /y BF42Radio.ini build\ >nul
if not exist build\BFVRadio.ini  copy /y BFVRadio.ini  build\ >nul

echo.
rem Type-check the daemon's POSIX half.
rem
rem The relay picks its platform with #ifdef, so the fork/pipe/execlp path that
rem runs on the game server is invisible to the only compiler on this machine --
rem and twice in a row that shipped a compile error to a Linux box in the middle
rem of a deployment. /Zs parses and type-checks without generating code, and
rem daemon\posix_shim.h stands in for the system headers. It will not catch
rem everything gcc would, but it catches editing code you cannot compile.
rem
rem /WX is the point. Both escapes so far were WARNINGS on gcc, not errors --
rem the daemon built and installed and only misbehaved later -- so a gate that
rem merely warns would have let both through exactly as before. Nothing here is
rem ever run or linked, so there is no cost to demanding it be spotless.
rem _CRT_SECURE_NO_WARNINGS silences MSVC's strncpy/inet_ntoa deprecation, which
rem is noise about a CRT this code never uses on its real platform.
cl /nologo /Zs /W3 /WX /D _CRT_SECURE_NO_WARNINGS /D BFR_FORCE_POSIX ^
   /I daemon daemon\bfradiod.c
if errorlevel 1 (
    echo.
    echo DAEMON POSIX SYNTAX CHECK FAILED -- this would not have built on Linux.
    exit /b 1
)

echo Built build\BF42Radio.dll (d3d8), build\BFVRadio.dll (d3d9),
echo       build\test_host.exe, build\bf42radiod.exe and build\bfvradiod.exe
endlocal
exit /b 0

rem ---------------------------------------------------------------------------
rem %1 = output name, %2 = gfx backend source, %3 = define selecting the backend
:buildgame
set NAME=%1
set GFXSRC=%2
set GAMEDEF=%3
set OBJ=build\obj_%NAME%
if not exist %OBJ% mkdir %OBJ%

echo Building %NAME%.dll (%GFXSRC%) ...
cl /nologo /c /MT /O2 /W3 /EHsc /GS- /D %GAMEDEF% ^
   /I third_party /I third_party\opus\include /Fo:%OBJ%\ /Fd:%OBJ%\ ^
   src\dllmain.cpp src\config.cpp src\entity.cpp src\hooks.cpp src\audio.cpp ^
   src\radio.cpp src\text.cpp src\overlay.cpp src\net.cpp src\remote.cpp ^
   src\stream.cpp src\tags.cpp src\transfer.cpp src\voice.cpp src\settings.cpp ^
   src\mumble.cpp src\mute.cpp src\art.cpp src\discord.cpp src\loudness.cpp ^
   src\%GFXSRC%.cpp
if errorlevel 1 (
    echo.
    echo %NAME% BUILD FAILED
    exit /b 1
)

link /nologo /DLL /SUBSYSTEM:WINDOWS /MACHINE:X86 /OUT:build\%NAME%.dll ^
     build\ma_impl.obj ^
     %OBJ%\dllmain.obj %OBJ%\config.obj %OBJ%\entity.obj %OBJ%\hooks.obj ^
     %OBJ%\audio.obj %OBJ%\radio.obj %OBJ%\text.obj %OBJ%\overlay.obj ^
     %OBJ%\net.obj %OBJ%\remote.obj %OBJ%\stream.obj %OBJ%\tags.obj ^
     %OBJ%\transfer.obj %OBJ%\voice.obj %OBJ%\settings.obj %OBJ%\mumble.obj ^
     %OBJ%\mute.obj %OBJ%\art.obj %OBJ%\discord.obj %OBJ%\loudness.obj ^
     %OBJ%\%GFXSRC%.obj ^
     third_party\opus\opus32.lib ^
     ole32.lib user32.lib advapi32.lib gdi32.lib ws2_32.lib
if errorlevel 1 (
    echo.
    echo %NAME% LINK FAILED
    exit /b 1
)
exit /b 0
