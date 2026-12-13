@echo off
setlocal
set "state=%LOCALAPPDATA%\OpenNote\server"
if not exist "%state%\" (
    mkdir "%state%"
    if errorlevel 1 exit /b 1
)
pushd "%state%" || exit /b 1
"%~dp0OpenNoteServer.exe" %*
set "result=%ERRORLEVEL%"
popd
exit /b %result%
