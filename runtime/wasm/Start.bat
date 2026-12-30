@echo off
rem WhiteRecomp in a web browser: the local server (finds the game in Steam) and the page opened
cd /d "%~dp0"
webserve.exe -open %*
pause
