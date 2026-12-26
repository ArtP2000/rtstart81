@echo off
rem Builds rtstart81 (x64, Release) with Visual Studio 2019. Output: build\Release\
setlocal
set OUT=%~dp0build\Release
set OLD=%OUT%\rtstart81.dll.%RANDOM%.old

rem A DLL that is loaded into explorer can't be overwritten, but it can be renamed:
rem move it aside so the linker can write the new one, and clean up copies that are no longer in use.
del /q "%OUT%\*.old" >nul 2>&1
if exist "%OUT%\rtstart81.dll" move /y "%OUT%\rtstart81.dll" "%OLD%" >nul 2>&1

cmake -S "%~dp0." -B "%~dp0build" -G "Visual Studio 16 2019" -A x64 || goto :failed
cmake --build "%~dp0build" --config Release || goto :failed
echo.
echo Built: %OUT%\rtstart81.exe and rtstart81.dll
exit /b 0

:failed
rem keep a usable DLL in place if the build failed
if not exist "%OUT%\rtstart81.dll" if exist "%OLD%" copy /y "%OLD%" "%OUT%\rtstart81.dll" >nul
exit /b 1
