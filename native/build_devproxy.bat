@echo off
rem dev build + loader so slotmog_dev.dll can be rebuilt with the game open. DONT SHIP
setlocal
cd /d "%~dp0"
call "%~dp0build.bat" || exit /b 1
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul
if not exist out\devproxy mkdir out\devproxy
cl /nologo /O2 /MT /EHsc /std:c++20 /LD /W3 /DWIN32_LEAN_AND_MEAN /D_CRT_SECURE_NO_WARNINGS ^
  "/DSLOTMOG_DEV_DLL=LR\"(%~dp0out\slotmog_dev.dll)\"" ^
  src\dev_loader.cpp src\version_proxy.cpp ^
  /Fo:out\devproxy\ /Fe:out\devproxy\version.dll /link /NOLOGO user32.lib
exit /b %errorlevel%
