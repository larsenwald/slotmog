// dev loader. goes in bin as version.dll and loads a copy of slotmog_dev.dll so the real one
// can be rebuilt with the game open. don't ship this
#include <windows.h>
#include <string>

#ifndef SLOTMOG_DEV_DLL
#error "SLOTMOG_DEV_DLL (path of out\\slotmog_dev.dll) must be defined"
#endif

namespace
{
DWORD WINAPI LoadDev(LPVOID)
{
	wchar_t local[MAX_PATH];
	if (!GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH)) return 0;
	std::wstring dir = std::wstring(local) + L"\\Slotmog";
	CreateDirectoryW(dir.c_str(), nullptr);
	dir += L"\\bin";
	CreateDirectoryW(dir.c_str(), nullptr);
	// new name every launch, old copy might still be locked
	const std::wstring copy = dir + L"\\slotmog_dev_" + std::to_wstring(GetTickCount64()) + L".dll";
	if (!CopyFileW(SLOTMOG_DEV_DLL, copy.c_str(), FALSE)) return 0;
	LoadLibraryW(copy.c_str());
	return 0;
}
}

BOOL APIENTRY DllMain(HMODULE mod, DWORD reason, LPVOID)
{
	if (reason == DLL_PROCESS_ATTACH) {
		DisableThreadLibraryCalls(mod);
		if (HANDLE t = CreateThread(nullptr, 0, LoadDev, nullptr, 0, nullptr)) CloseHandle(t);
	}
	return TRUE;
}
