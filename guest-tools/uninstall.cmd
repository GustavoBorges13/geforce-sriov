@echo off
rem Removes NVIDIA's guest driver and the changes of install.cmd, asking before each step ("uninstall.cmd /yes" asks nothing,
rem "/keepdriver" keeps NVIDIA's driver).
call "%~dp0install.cmd" %* /uninstall
exit /b %errorlevel%
