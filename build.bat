@echo off
rem Builds ddraw.dll (32-bit) with Visual Studio 2022. Usage: build.bat [debug]
setlocal
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars32.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist build mkdir build
set OPT=/O2 /DNDEBUG
if "%1"=="debug" set OPT=/Od /Zi
set IMGUI=vendor\include\imgui\imgui.cpp vendor\include\imgui\imgui_draw.cpp vendor\include\imgui\imgui_tables.cpp vendor\include\imgui\imgui_widgets.cpp vendor\include\imgui\imgui_impl_opengl3.cpp vendor\include\imgui\imgui_impl_win32.cpp
cl /nologo /std:c++17 /EHsc /MT /W3 /wd4244 /wd4267 /wd4305 /wd4996 %OPT% /Zi /Ivendor\include /Ivendor\include\imgui /Fobuild\ /Fdbuild\ ^
  src\main.cpp src\ddraw.cpp src\d3d.cpp src\render.cpp src\hd.cpp src\game.cpp src\dinput.cpp src\proj.cpp src\terrain.cpp src\models.cpp src\clarity.cpp src\waves.cpp src\rt_bridge.cpp src\menu.cpp %IMGUI% ^
  /LD /Fe:build\ddraw.dll /link /DEF:src\ddraw.def /DEBUG /OPT:REF /OPT:ICF vendor\lib\glew32s.lib opengl32.lib user32.lib gdi32.lib dxguid.lib ole32.lib winmm.lib || exit /b 1
echo built build\ddraw.dll
