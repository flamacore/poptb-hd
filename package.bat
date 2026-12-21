@echo off
rem Puts the release files in dist\ and zips them (build.bat and poprt\build.bat first). Never NVIDIA DLLs.
setlocal
cd /d "%~dp0"
if exist dist rmdir /s /q dist
mkdir dist\poptb-hd\licenses || exit /b 1
copy /y build\ddraw.dll dist\poptb-hd\ >nul || exit /b 1
copy /y poprt\bin\poprt.exe dist\poptb-hd\ >nul || exit /b 1
copy /y poprt\bin\poprt_nvngx.dll_forwarder.dll dist\poptb-hd\ >nul || exit /b 1
copy /y INSTALL.txt dist\poptb-hd\ >nul || exit /b 1
copy /y poprt\LICENSE dist\poptb-hd\licenses\poprt.txt >nul
copy /y vendor\include\imgui\LICENSE.txt dist\poptb-hd\licenses\imgui.txt >nul
copy /y vendor\include\GL\LICENSE.txt dist\poptb-hd\licenses\glew.txt >nul
copy /y vendor\include\stb\LICENSE.txt dist\poptb-hd\licenses\stb.txt >nul
powershell -NoProfile -Command "Compress-Archive -Force -Path dist\poptb-hd\* -DestinationPath dist\poptb-hd.zip" || exit /b 1
echo packaged dist\poptb-hd.zip
