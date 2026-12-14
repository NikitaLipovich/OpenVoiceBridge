@echo off
rem Builds hphost.dll: the firmware's main/hp_path.c with MSVC /W4 /WX (plan u1-audio-fix goal 005). based on build_tune.cmd.
rem Output: tools\ota_test\build\hphost.dll (ignored by git). tools\tests\test_hp_path.py runs this when the DLL is missing or older.
setlocal
set M=%~dp0..\..\main
set OUT=%~dp0build\hp
if not exist "%OUT%" mkdir "%OUT%"
set VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat
if not "%OTA_VCVARS%"=="" set VCVARS=%OTA_VCVARS%
call "%VCVARS%" >nul
cl /nologo /W4 /WX /O2 /fp:strict /LD /D_CRT_SECURE_NO_WARNINGS /I "%M%" "%M%\hp_path.c" "%~dp0hp_host.c" /Fo"%OUT%\\" /Fe"%~dp0build\hphost.dll"
