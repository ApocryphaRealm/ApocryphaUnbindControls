@echo off
setlocal
REM Compiles tools\pad_codes_check.cpp (include\PadCodesCore.h: the Xbox - PlayStation relabel, the touch pad included -
REM 1.7.0) with MSVC and runs it.
call "%~dp0..\find-msvc.bat"
if errorlevel 1 exit /b 1
set OUT=%TEMP%\uvc-pad-codes-check-build
if not exist "%OUT%" mkdir "%OUT%"
cl /nologo /std:c++20 /EHsc /O2 /W4 /Fo"%OUT%\\" /Fe"%OUT%\pad_codes_check.exe" "%~dp0pad_codes_check.cpp" >"%OUT%\cl.log" || (type "%OUT%\cl.log" & exit /b 1)
"%OUT%\pad_codes_check.exe" %*
