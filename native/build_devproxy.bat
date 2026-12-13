@echo off
rem dev only, dont ship
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0"
if not exist out\devproxy mkdir out\devproxy
cl /nologo /O2 /MT /EHsc /std:c++20 /LD /W3 /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS ^
  /I third_party\minhook\include /I third_party\imgui ^
  src\slotmog.cpp src\picker.cpp src\game_addresses.cpp src\empty_slots.cpp src\save_looks.cpp src\ui.cpp src\net_sync.cpp src\version_proxy.cpp ^
  third_party\imgui\imgui.cpp third_party\imgui\imgui_draw.cpp third_party\imgui\imgui_tables.cpp third_party\imgui\imgui_widgets.cpp ^
  third_party\imgui\backends\imgui_impl_dx11.cpp third_party\imgui\backends\imgui_impl_win32.cpp ^
  third_party\minhook\src\buffer.c third_party\minhook\src\hook.c third_party\minhook\src\trampoline.c ^
  third_party\minhook\src\hde\hde64.c ^
  /Fo:out\devproxy\ /Fe:out\devproxy\version.dll /link /NOLOGO user32.lib d3d11.lib dxgi.lib d3dcompiler.lib gdi32.lib dwmapi.lib
exit /b %errorlevel%
