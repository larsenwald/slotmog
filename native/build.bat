@echo off
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0"
set "output=out"
set "probe="
if /i "%~1"=="noesis-probe" (
  set "output=out\noesis-probe"
  set "probe=/DSLOTMOG_NOESIS_PROBE src\noesis_probe.cpp"
)
if not exist "%output%" mkdir "%output%"
cl /nologo /O2 /MT /EHsc /std:c++20 /LD /W3 /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS ^
  /I third_party\minhook\include /I third_party\imgui ^
  %probe% src\slotmog.cpp src\picker.cpp src\game_addresses.cpp src\empty_slots.cpp src\save_looks.cpp src\ui.cpp src\net_sync.cpp ^
  third_party\imgui\imgui.cpp third_party\imgui\imgui_draw.cpp third_party\imgui\imgui_tables.cpp third_party\imgui\imgui_widgets.cpp ^
  third_party\imgui\backends\imgui_impl_dx11.cpp third_party\imgui\backends\imgui_impl_win32.cpp ^
  third_party\minhook\src\buffer.c third_party\minhook\src\hook.c third_party\minhook\src\trampoline.c ^
  third_party\minhook\src\hde\hde64.c ^
  /Fo:%output%\ /Fe:%output%\slotmog_dev.dll /link /NOLOGO user32.lib d3d11.lib dxgi.lib d3dcompiler.lib gdi32.lib dwmapi.lib
exit /b %errorlevel%
