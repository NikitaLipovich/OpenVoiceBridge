@echo off
rem Builds tunehost.dll: the firmware's main/tune_params.c with MSVC /W4 /WX (plan u1-audio-fix goal 002). based on build_agc.cmd.
rem Output: tools\ota_test\build\tunehost.dll (ignored by git). tools\tests\test_tune_params.py runs this when the DLL is missing or older.
setlocal
set M=%~dp0..\..\main
set OUT=%~dp0build\tune
if not exist "%OUT%" mkdir "%OUT%"
set VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat
if not "%OTA_VCVARS%"=="" set VCVARS=%OTA_VCVARS%
call "%VCVARS%" >nul
cl /nologo /W4 /WX /O2 /fp:strict /LD /D_CRT_SECURE_NO_WARNINGS /I "%M%" "%M%\tune_params.c" "%~dp0tune_host.c" /Fo"%OUT%\\" /Fe"%~dp0build\tunehost.dll"
