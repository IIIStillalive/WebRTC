@echo off
rem Ninja build lives outside build/ because the Visual Studio IDE owns build/.
call "G:\VS\Common7\Tools\VsDevCmd.bat" -arch=amd64 -host_arch=amd64 >nul 2>&1
cmake -S "G:\WebRTC" -B "G:\WebRTC\build-ninja" -G Ninja -DCMAKE_BUILD_TYPE=Debug -DCMAKE_TOOLCHAIN_FILE=G:/vcpkg/scripts/buildsystems/vcpkg.cmake -DVCPKG_INSTALLED_DIR=G:/WebRTC/build/vcpkg_installed
