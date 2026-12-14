@echo off
rem Builds s3codec.dll: the S3 firmware's s3_eth_bridge/main/s3_codec.c with MSVC /W4 /WX (u1-audio-fix 001). based on
rem build_agc.cmd. Output: tools\ota_test\build\s3codec.dll (ignored by git). tools\bench\s3_codec.py runs this when missing.
setlocal
set S=%~dp0..\..\..\s3_eth_bridge\main
set OUT=%~dp0build\s3codec
if not exist "%OUT%" mkdir "%OUT%"
set VCVARS=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat
if not "%OTA_VCVARS%"=="" set VCVARS=%OTA_VCVARS%
call "%VCVARS%" >nul
cl /nologo /W4 /WX /O2 /LD /DS3_CODEC_DLL "%S%\s3_codec.c" /Fo"%OUT%\\" /Fe"%~dp0build\s3codec.dll"
