@echo off
rem Builds TwinPath on a Windows host: opens the SDP 8.0 environment, then runs make.
rem Set QNX_SDP_ENV to your qnxsdp-env.bat if it is somewhere else.
if "%QNX_SDP_ENV%"=="" set QNX_SDP_ENV=C:\hackathons\qnx-global\_qnx\qnx800\qnxsdp-env.bat
call "%QNX_SDP_ENV%" >nul || exit /b 1
cd /d "%~dp0"
make %*
