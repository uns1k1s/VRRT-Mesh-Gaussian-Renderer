@echo off
setlocal
pushd "%~dp0" || exit /b 1

rem Use the SDK selected by an existing CMake build or prepare a local one.
if not defined FASTVRRT_SDK if not exist "out\CMakeCache.txt" (
    set "FASTVRRT_SDK=%CD%\out\sdk"
    if not exist "out\sdk\OMM\bin\Release\omm-lib.dll" (
        python tools\prepare.py || goto failed
    )
)

cmake -S . -B out -G "Visual Studio 17 2022" -A x64 || goto failed
cmake --build out --config Release --target fast_vrrt --parallel 6 -- /nr:false || goto failed
echo Built out\Release\FastVRRT.exe
popd
exit /b 0

:failed
echo Build failed. See docs\Dependencies.md for prerequisites and troubleshooting. 1>&2
popd
exit /b 1
