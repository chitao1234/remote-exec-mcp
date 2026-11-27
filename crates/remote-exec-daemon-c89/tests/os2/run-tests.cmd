@echo off
set FAILED=0
c89-test-core.exe
if errorlevel 1 set FAILED=1
c89-test-wire.exe
if errorlevel 1 set FAILED=1
c89-test-yamux.exe
if errorlevel 1 set FAILED=1
c89-peer.exe
if errorlevel 1 set FAILED=1
if "%FAILED%"=="1" goto failed
echo ALL OS/2 TESTS PASSED
goto done
:failed
echo OS/2 TESTS FAILED
:done
