@echo off
rem Builds poprt.exe (64-bit DLSS and ray tracing helper) and its DLSS 5 forwarder. Needs Visual Studio 2022 and the
rem NVIDIA DLSS SDK (github.com/NVIDIA/DLSS: include\ and lib\Windows_x86_64\x64\nvsdk_ngx_s.lib), path in DLSS_SDK.
rem   set DLSS_SDK=C:\path\to\DLSS & poprt\build.bat [game folder to copy into]
set "PATH=%PATH%;C:\Program Files (x86)\Microsoft Visual Studio\Installer;C:\Windows\System32"
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0"
if not defined DLSS_SDK (echo set DLSS_SDK first & exit /b 1)
set "NGXLIB=%DLSS_SDK%\lib\Windows_x86_64\x64\nvsdk_ngx_s.lib"
if not exist "%NGXLIB%" set "NGXLIB=%DLSS_SDK%\lib\nvsdk_ngx_s.lib"
if not exist bin mkdir bin
rem ray tracing shader (Windows SDK dxc)
set "DXC=C:\Program Files (x86)\Windows Kits\10\Redist\D3D\x64\dxc.exe"
"%DXC%" -nologo -T cs_6_5 -E trace -O3 rt.hlsl -Fh bin\rt_trace.h -Vn g_rt_trace || exit /b 1
cl /nologo /O2 /W3 /EHsc /std:c++17 /MT /I "%DLSS_SDK%\include" /I bin poprt.cpp /Fo:bin\ /Fe:bin\poprt.exe /link /SUBSYSTEM:WINDOWS user32.lib shell32.lib advapi32.lib "%NGXLIB%" || exit /b 1
rem DLSS 5 (unofficial): the model only accepts callers whose file name contains "nvngx.dll", hence this forwarder
cl /nologo /O2 /W3 /LD nr_forwarder.c /Fo:bin\ /Fe:bin\poprt_nvngx.dll_forwarder.dll /link /NOIMPLIB /NOEXP || exit /b 1
if not "%~1"=="" (copy /y bin\poprt.exe "%~1\" >nul && copy /y bin\poprt_nvngx.dll_forwarder.dll "%~1\" >nul && echo copied to %~1)
echo built poprt
