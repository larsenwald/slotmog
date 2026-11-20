// bin\version.dll. windows loads this one before System32 so that's how we get in. everything is forwarded to the
// real dll
#include <windows.h>

namespace {
HMODULE RealVersion() {
    static HMODULE h = [] {
        wchar_t path[MAX_PATH];
        UINT n = GetSystemDirectoryW(path, MAX_PATH);
        if (!n || n > MAX_PATH - 16) return (HMODULE)nullptr;
        lstrcatW(path, L"\\version.dll");
        return LoadLibraryW(path);
    }();
    return h;
}
template <class F> F Real(const char* name) {
    HMODULE h = RealVersion();
    return h ? reinterpret_cast<F>(GetProcAddress(h, name)) : nullptr;
}
}

#define FWD(ret, fail, name, params, args)                                              \
    extern "C" ret WINAPI px_##name params {                                            \
        static auto real_ = Real<ret(WINAPI*) params>(#name);                               \
        if (!real_) { SetLastError(ERROR_PROC_NOT_FOUND); return fail; }                    \
        return real_ args;                                                                \
    }                                                                                   \
    __pragma(comment(linker, "/export:" #name "=px_" #name))

FWD(BOOL, FALSE, GetFileVersionInfoA, (LPCSTR a, DWORD b, DWORD c, LPVOID d), (a, b, c, d))
FWD(BOOL, FALSE, GetFileVersionInfoW, (LPCWSTR a, DWORD b, DWORD c, LPVOID d), (a, b, c, d))
FWD(BOOL, FALSE, GetFileVersionInfoExA, (DWORD f, LPCSTR a, DWORD b, DWORD c, LPVOID d), (f, a, b, c, d))
FWD(BOOL, FALSE, GetFileVersionInfoExW, (DWORD f, LPCWSTR a, DWORD b, DWORD c, LPVOID d), (f, a, b, c, d))
FWD(DWORD, 0, GetFileVersionInfoSizeA, (LPCSTR a, LPDWORD b), (a, b))
FWD(DWORD, 0, GetFileVersionInfoSizeW, (LPCWSTR a, LPDWORD b), (a, b))
FWD(DWORD, 0, GetFileVersionInfoSizeExA, (DWORD f, LPCSTR a, LPDWORD b), (f, a, b))
FWD(DWORD, 0, GetFileVersionInfoSizeExW, (DWORD f, LPCWSTR a, LPDWORD b), (f, a, b))
FWD(BOOL, FALSE, GetFileVersionInfoByHandle, (DWORD f, HANDLE h, LPVOID* p, LPDWORD s), (f, h, p, s))
FWD(DWORD, 0, VerFindFileA, (DWORD a, LPCSTR b, LPCSTR c, LPCSTR d, LPSTR e, PUINT f, LPSTR g, PUINT h), (a, b, c, d, e, f, g, h))
FWD(DWORD, 0, VerFindFileW, (DWORD a, LPCWSTR b, LPCWSTR c, LPCWSTR d, LPWSTR e, PUINT f, LPWSTR g, PUINT h), (a, b, c, d, e, f, g, h))
FWD(DWORD, 0, VerInstallFileA, (DWORD a, LPCSTR b, LPCSTR c, LPCSTR d, LPCSTR e, LPCSTR f, LPSTR g, PUINT h), (a, b, c, d, e, f, g, h))
FWD(DWORD, 0, VerInstallFileW, (DWORD a, LPCWSTR b, LPCWSTR c, LPCWSTR d, LPCWSTR e, LPCWSTR f, LPWSTR g, PUINT h), (a, b, c, d, e, f, g, h))
FWD(DWORD, 0, VerLanguageNameA, (DWORD a, LPSTR b, DWORD c), (a, b, c))
FWD(DWORD, 0, VerLanguageNameW, (DWORD a, LPWSTR b, DWORD c), (a, b, c))
FWD(BOOL, FALSE, VerQueryValueA, (LPCVOID a, LPCSTR b, LPVOID* c, PUINT d), (a, b, c, d))
FWD(BOOL, FALSE, VerQueryValueW, (LPCVOID a, LPCWSTR b, LPVOID* c, PUINT d), (a, b, c, d))
