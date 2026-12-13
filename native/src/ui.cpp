// imgui panel, hooks Present and WndProc
#include "ui.h"

#ifndef SLOTMOG_RELEASE
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <atomic>
#include <cstdio>
#include "MinHook.h"
#include "imgui.h"
#include "backends/imgui_impl_dx11.h"
#include "backends/imgui_impl_win32.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);
#endif

namespace ui {

std::mutex mx;
std::vector<Action> actions;
#ifndef SLOTMOG_RELEASE
Model model;
bool expanded = false;
PickRequest pickRequest;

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

const char* SlotLabel(int s) {
    switch (s) {
    case 0: return "Helmet";       case 1: return "Armour";       case 2: return "Cloak";
    case 3: return "Main hand";    case 4: return "Off hand";     case 5: return "Ranged";
    case 6: return "Ranged off hand"; case 9: return "Boots";     case 10: return "Gloves";
    case 17: return "Camp clothes"; case 18: return "Camp shoes";
    default: return "Slot";
    }
}

// what can go on what
//   armour <-> camp clothes, boots <-> camp shoes
//   main hand: any melee, no shields
//   off hand: shield or 1H. shields need a real off hand item, there's nowhere to put one away
//   ranged: any ranged, off hand only hand crossbows
bool FitsSlot(int slot, Candidate const& c, bool slotHasItem) {
    auto group = [](int s) {
        switch (s) { case 1: case 17: return 1; case 9: case 18: return 9; case 3: case 4: return 3; case 5: case 6: return 5; default: return s; }
    };
    if (group(slot) != group(c.slot)) return false;
    constexpr uint32_t TwoHanded = 0x400;
    bool twoHanded = c.weapon && (c.weaponFlags & TwoHanded);
    switch (slot) {
    case 3: return c.weapon;
    case 4: return !twoHanded && (c.weapon || slotHasItem);
    case 6: return c.weapon && !twoHanded;
    default: return true;
    }
}

void Style() {
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 6; st.FrameRounding = 4; st.ChildRounding = 4; st.PopupRounding = 4; st.ScrollbarRounding = 4;
    st.WindowPadding = ImVec2(18, 16); st.FramePadding = ImVec2(10, 5); st.ItemSpacing = ImVec2(8, 7);
    st.WindowBorderSize = 1; st.FrameBorderSize = 0; st.ScrollbarSize = 12;
    ImVec4* c = st.Colors;
    const ImVec4 gold(0.83f, 0.69f, 0.42f, 1.f), goldDim(0.55f, 0.45f, 0.27f, 1.f);
    c[ImGuiCol_Text] = ImVec4(0.90f, 0.86f, 0.78f, 1.f);
    c[ImGuiCol_TextDisabled] = ImVec4(0.55f, 0.52f, 0.47f, 1.f);
    c[ImGuiCol_WindowBg] = ImVec4(0.07f, 0.06f, 0.05f, 0.94f);
    c[ImGuiCol_ChildBg] = ImVec4(0.11f, 0.09f, 0.08f, 0.85f);
    c[ImGuiCol_PopupBg] = ImVec4(0.09f, 0.08f, 0.07f, 0.97f);
    c[ImGuiCol_Border] = ImVec4(0.45f, 0.37f, 0.23f, 0.70f);
    c[ImGuiCol_TitleBg] = c[ImGuiCol_TitleBgCollapsed] = ImVec4(0.10f, 0.08f, 0.06f, 0.95f);
    c[ImGuiCol_TitleBgActive] = ImVec4(0.16f, 0.12f, 0.08f, 0.98f);
    c[ImGuiCol_Button] = ImVec4(0.24f, 0.19f, 0.12f, 1.f);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.38f, 0.29f, 0.16f, 1.f);
    c[ImGuiCol_ButtonActive] = goldDim;
    c[ImGuiCol_Header] = ImVec4(0.24f, 0.19f, 0.12f, 1.f);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.38f, 0.29f, 0.16f, 1.f);
    c[ImGuiCol_HeaderActive] = goldDim;
    c[ImGuiCol_FrameBg] = ImVec4(0.14f, 0.12f, 0.10f, 1.f);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.20f, 0.16f, 0.12f, 1.f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(0.30f, 0.24f, 0.16f, 1.f);
    c[ImGuiCol_Separator] = ImVec4(0.45f, 0.37f, 0.23f, 0.45f);
    c[ImGuiCol_CheckMark] = gold;
}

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
    Style();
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

int g_picking = -1;          // open slot
uint64_t g_pickingChr = 0;

void Push(Action a) { std::lock_guard<std::mutex> lk(mx); actions.push_back(std::move(a)); }

void Draw(Model const& m) {
    const ImVec4 gold(0.83f, 0.69f, 0.42f, 1.f), muted(0.62f, 0.58f, 0.52f, 1.f);
    ImGui::SetNextWindowPos(ImVec2(ImGui::GetIO().DisplaySize.x * 0.70f, ImGui::GetIO().DisplaySize.y * 0.12f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(ImGui::GetIO().DisplaySize.x * 0.22f, ImGui::GetIO().DisplaySize.y * 0.70f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowCollapsed(true, ImGuiCond_FirstUseEver);
    PickRequest req;
    {
        std::lock_guard<std::mutex> lk(mx);
        if (pickRequest.chr == m.chr) {
            req = pickRequest;
            pickRequest = {};
        }
    }
    if (req.slot >= 0) {
        ImGui::SetNextWindowCollapsed(false);
        ImGui::SetNextWindowFocus();
        g_picking = req.slot;
        g_pickingChr = m.chr;
    }
    bool body = ImGui::Begin("Slotmog###slotmog", nullptr, 0);
    { std::lock_guard<std::mutex> lk(mx); expanded = body; }
    if (!body) { ImGui::End(); return; }
    if (m.chr != g_pickingChr) { g_picking = -1; g_pickingChr = m.chr; }

    ImGui::PushFont(g_title);
    ImGui::TextColored(gold, "%s", m.charName.empty() ? "Appearance" : m.charName.c_str());
    ImGui::PopFont();
    ImGui::TextColored(muted, "Choose how each slot looks. Gear and stats stay the same.");
    ImGui::Separator();

    ImGui::BeginChild("slots", ImVec2(0, 0), ImGuiChildFlags_None);
    for (auto const& s : m.slots) {
        ImGui::PushID(s.slot);
        ImGui::Spacing();
        ImGui::TextColored(muted, "%s", SlotLabel(s.slot));
        if (s.hidden) { ImGui::SameLine(); ImGui::TextColored(muted, "  (hidden)"); }
        if (s.hasLook) {
            ImGui::TextColored(gold, "%s", s.look.c_str());
            if (s.hasItem) { ImGui::SameLine(); ImGui::TextColored(muted, "(wearing %s)", s.item.c_str()); }
        } else {
            ImGui::TextUnformatted(s.hasItem ? s.item.c_str() : "Empty");
        }
        bool open = g_picking == s.slot;
        if (ImGui::Button(open ? "Close" : "Change look")) g_picking = open ? -1 : s.slot;
        if (s.hasLook) {
            ImGui::SameLine();
            if (ImGui::Button("Remove look")) { Push({ m.chr, s.slot, Action::Clear }); if (g_picking == s.slot) g_picking = -1; }
        }
        if (s.canHide) {
            ImGui::SameLine();
            if (ImGui::Button(s.hidden ? "Show" : "Hide")) Push({ m.chr, s.slot, s.hidden ? Action::Show : Action::Hide });
        }
        if (g_picking == s.slot) {
            int shown = 0;
            ImGui::Indent();
            for (auto const& c : m.cands) {
                if (!FitsSlot(s.slot, c, s.hasItem)) continue;
                shown++;
                ImGui::PushID(shown);
                if (ImGui::Selectable(c.name.empty() ? c.guid.c_str() : c.name.c_str())) { Push({ m.chr, s.slot, Action::Set, c.guid, c.name }); g_picking = -1; }
                ImGui::PopID();
            }
            if (!shown) ImGui::TextColored(muted, "Nothing in this character's bags fits this slot.");
            ImGui::Unindent();
        }
        ImGui::Separator();
        ImGui::PopID();
    }
    ImGui::EndChild();
    ImGui::End();
}

// dev: 30 fps cap so my pc isn't screaming
void DevFrameCap() {
    static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    static LARGE_INTEGER freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    static LONGLONG next = 0;
    const LONGLONG period = freq.QuadPart / 30;
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (next == 0 || now.QuadPart - next > period * 4) next = now.QuadPart;   // first frame or we were stuck
    next += period;
    LONGLONG wait = next - now.QuadPart;
    if (wait <= 0 || !timer) return;
    LARGE_INTEGER due; due.QuadPart = -(wait * 10000000 / freq.QuadPart);   // relative, 100ns
    if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, INFINITE);
}

HRESULT STDMETHODCALLTYPE hk_Present(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (!g_ready && !g_failed) {
        g_ready = InitImGui(sc);
        if (!g_ready) { g_failed = true; Log("panel: could not attach to the game's renderer"); }
    }
    if (g_ready) {
        Model m;
        { std::lock_guard<std::mutex> lk(mx); if (model.open) m = model; }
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
    HRESULT hr = o_Present(sc, sync, flags);
    DevFrameCap();
    return hr;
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
#endif

bool Fits(int slot, Candidate const& c, bool slotHasItem) { return FitsSlot(slot, c, slotHasItem); }

}
