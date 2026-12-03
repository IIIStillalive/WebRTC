@echo off
rem Ninja build lives outside build/ because the Visual Studio IDE owns build/.
call "G:\VS\Common7\Tools\VsDevCmd.bat" -arch=amd64 -host_arch=amd64 >nul 2>&1
cmake --build "G:\WebRTC\build-ninja"
