@echo off
rem Builds ulgainhost.dll: the firmware's main/ul_gain.c + main/call_agc.c with MSVC /W4 /WX (plan u1-audio-fix goal 003).
rem based on build_agc.cmd. Output: tools\ota_test\build\ulgainhost.dll (ignored by git). tools\bench\ulgain.py runs this
rem when the DLL is missing or older than the sources.
setlocal
set M=%~dp0..\..\main
set OUT=%~dp0build\ulgain
if not exist "%OUT%" mkdir "%OUT%"
set VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat
if not "%OTA_VCVARS%"=="" set VCVARS=%OTA_VCVARS%
call "%VCVARS%" >nul
cl /nologo /W4 /WX /O2 /fp:strict /LD /I "%M%" "%M%\ul_gain.c" "%M%\call_agc.c" "%~dp0ul_gain_host.c" /Fo"%OUT%\\" /Fe"%~dp0build\ulgainhost.dll"
