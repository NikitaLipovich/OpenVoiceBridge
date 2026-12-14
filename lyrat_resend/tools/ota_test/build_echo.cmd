@echo off
rem Builds echohost.dll: the firmware's main/echo_howl.c with MSVC /W4 /WX (plan u1-audio-fix goal 004). based on build_agc.cmd.
rem Output: tools\ota_test\build\echohost.dll (ignored by git). tools\dsp\echo_offline.py runs this when the DLL is missing or older.
setlocal
set M=%~dp0..\..\main
set OUT=%~dp0build\echo
if not exist "%OUT%" mkdir "%OUT%"
set VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat
if not "%OTA_VCVARS%"=="" set VCVARS=%OTA_VCVARS%
call "%VCVARS%" >nul
cl /nologo /W4 /WX /O2 /fp:strict /LD /I "%M%" "%M%\echo_howl.c" "%~dp0echo_host.c" /Fo"%OUT%\\" /Fe"%~dp0build\echohost.dll"
