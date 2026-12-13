@echo off
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
cd /d "%~dp0"
if not exist out\release mkdir out\release
cl /nologo /O2 /MT /EHsc /std:c++20 /LD /W3 /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS /DSLOTMOG_RELEASE ^
  /I third_party\minhook\include ^
  src\slotmog.cpp src\picker.cpp src\game_addresses.cpp src\empty_slots.cpp src\save_looks.cpp src\ui.cpp src\net_sync.cpp src\version_proxy.cpp ^
  third_party\minhook\src\buffer.c third_party\minhook\src\hook.c third_party\minhook\src\trampoline.c ^
  third_party\minhook\src\hde\hde64.c ^
  /Fo:out\release\ /Fe:out\release\version.dll /link /NOLOGO user32.lib
exit /b %errorlevel%
