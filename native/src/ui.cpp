// imgui panel, hooks Present and WndProc
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <atomic>
#include <cstdio>
#include "MinHook.h"
#include "imgui.h"
#include "backends/imgui_impl_dx11.h"
#include "backends/imgui_impl_win32.h"
#include "ui.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace ui {

std::mutex mx;
Model model;
std::vector<Action> actions;
bool expanded = false;
int pickRequest = -1;

namespace {

LogFn Log = nullptr;
std::string g_ini;
using Present_t = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
Present_t o_Present = nullptr;
void* g_presentTarget = nullptr;
bool g_ready = false, g_failed = false;
HWND g_hwnd = nullptr;
WNDPROC g_oldWndProc = nullptr;
ID3D11Device* g_dev = nullptr;
ID3D11DeviceContext* g_ctx = nullptr;
ImFont* g_body = nullptr;
ImFont* g_title = nullptr;
std::atomic<bool> g_wantMouse{ false }, g_wantKeys{ false };

bool InitImGui(IDXGISwapChain* sc) {
    DXGI_SWAP_CHAIN_DESC d{};
    if (FAILED(sc->GetDesc(&d)) || FAILED(sc->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&g_dev)))) return false;
    g_dev->GetImmediateContext(&g_ctx);
    g_hwnd = d.OutputWindow;
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = g_ini.c_str();
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
    float scale = d.BufferDesc.Height >= 1400 ? 1.35f : 1.0f;
    g_body = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\georgia.ttf", 19.f * scale);
    g_title = io.Fonts->AddFontFromFileTTF("C:\\Windows\\Fonts\\georgiab.ttf", 25.f * scale);
    if (!g_body) g_body = io.Fonts->AddFontDefault();
    if (!g_title) g_title = g_body;
    ImGui::GetStyle().ScaleAllSizes(scale);
    ImGui_ImplWin32_Init(g_hwnd);
    ImGui_ImplDX11_Init(g_dev, g_ctx);
    g_oldWndProc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(+[](HWND h, UINT m, WPARAM w, LPARAM l) -> LRESULT {
        if (g_ready) {
            ImGui_ImplWin32_WndProcHandler(h, m, w, l);
            bool mouse = (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST) || m == WM_INPUT;
            bool keys = (m >= WM_KEYFIRST && m <= WM_KEYLAST);
            if ((mouse && g_wantMouse) || (keys && g_wantKeys)) {
                if (m == WM_INPUT) return DefWindowProcW(h, m, w, l);
                return 0;   // panel has the mouse
            }
        }
        return CallWindowProcW(g_oldWndProc, h, m, w, l);
    })));
    Log("panel ready (%ux%u, window %p)", d.BufferDesc.Width, d.BufferDesc.Height, g_hwnd);
    return true;
}

void Push(Action a) { std::lock_guard<std::mutex> lk(mx); actions.push_back(std::move(a)); }

void Draw(Model const&) {
    ImGui::Begin("Slotmog");
    ImGui::TextUnformatted("hello");
    ImGui::End();
}

HRESULT STDMETHODCALLTYPE hk_Present(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (!g_ready && !g_failed) {
        g_ready = InitImGui(sc);
        if (!g_ready) { g_failed = true; Log("panel: could not attach to the game's renderer"); }
    }
    if (g_ready) {
        Model m;
        { std::lock_guard<std::mutex> lk(mx); if (model.open) m = model; }
        m.open = true;   // TODO only while the sheet is open
        if (!m.open) { std::lock_guard<std::mutex> lk(mx); expanded = false; }
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        if (m.open) Draw(m);
        ImGui::Render();
        ImGuiIO& io = ImGui::GetIO();
        g_wantMouse = m.open && io.WantCaptureMouse;
        g_wantKeys = m.open && io.WantCaptureKeyboard;
        ID3D11Texture2D* bb = nullptr;
        if (m.open && SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&bb)))) {
            ID3D11RenderTargetView* rtv = nullptr;
            if (SUCCEEDED(g_dev->CreateRenderTargetView(bb, nullptr, &rtv))) {
                ID3D11RenderTargetView* oldRtv[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
                ID3D11DepthStencilView* oldDsv = nullptr;
                g_ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtv, &oldDsv);
                g_ctx->OMSetRenderTargets(1, &rtv, nullptr);
                ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
                g_ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, oldRtv, oldDsv);
                for (auto* r : oldRtv) if (r) r->Release();
                if (oldDsv) oldDsv->Release();
                rtv->Release();
            }
            bb->Release();
        }
    }
    return o_Present(sc, sync, flags);
}

}

bool Install(LogFn log, std::wstring const& dir) {
    Log = log;
    char buf[MAX_PATH * 2];
    WideCharToMultiByte(CP_UTF8, 0, (dir + L"\\panel.ini").c_str(), -1, buf, sizeof buf, nullptr, nullptr);
    g_ini = buf;
    // dummy device + swapchain just to get Present's address
    WNDCLASSEXW wc{ sizeof(wc) };
    wc.lpfnWndProc = DefWindowProcW; wc.hInstance = GetModuleHandleW(nullptr); wc.lpszClassName = L"SlotmogProbe";
    RegisterClassExW(&wc);
    HWND hw = CreateWindowW(wc.lpszClassName, L"", WS_OVERLAPPEDWINDOW, 0, 0, 64, 64, nullptr, nullptr, wc.hInstance, nullptr);
    DXGI_SWAP_CHAIN_DESC sd{};
    sd.BufferCount = 1; sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hw; sd.SampleDesc.Count = 1; sd.Windowed = TRUE; sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    IDXGISwapChain* sc = nullptr; ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, nullptr, &ctx);
    if (SUCCEEDED(hr)) g_presentTarget = (*reinterpret_cast<void***>(sc))[8];
    if (sc) sc->Release();
    if (ctx) ctx->Release();
    if (dev) dev->Release();
    DestroyWindow(hw);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    if (!g_presentTarget) { Log("panel: no DX11 swap chain (hr %08lx)", hr); return false; }
    if (MH_CreateHook(g_presentTarget, reinterpret_cast<void*>(&hk_Present), reinterpret_cast<void**>(&o_Present)) != MH_OK) { Log("panel: Present hook failed"); return false; }
    return true;
}

void Shutdown() {
    if (g_hwnd && g_oldWndProc) SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_oldWndProc));
    if (g_ready) {
        g_ready = false;
        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
    }
    if (g_ctx) { g_ctx->Release(); g_ctx = nullptr; }
    if (g_dev) { g_dev->Release(); g_dev = nullptr; }
}

}
