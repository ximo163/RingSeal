/*
 * RsApp.cpp — DX11 壳实现。结构参照 imgui example_win32_directx11，
 * 差异：回调驱动的渲染、资源集中清理、DPI 缩放、RsTheme/RsFont 接线。
 *
 * 清理纪律（CLAUDE.md「句柄与内存每条错误分支都要有清理」）：
 * 初始化按顺序推进，失败时逆序解注册/释放已拿到的每一件资源。
 */

#include "RsApp.h"

#include <d3d11.h>
#include <cstdio> /* _snwprintf_s 的 MSVC 声明在 <cstdio>（同 RsFont.cpp） */

#include "imgui.h"
#include "backends/imgui_impl_win32.h"
#include "backends/imgui_impl_dx11.h"

#include "RsTheme.h"
#include "RsFont.h"

/* imgui_impl_win32 的消息处理（在 backend 内实现）。 */
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace
{
    struct AppState
    {
        /* Win32 */
        HWND     hwnd = nullptr;
        HINSTANCE hinst = nullptr;
        wchar_t  wnd_class[64] = {};

        /* D3D11 */
        ID3D11Device*           device = nullptr;
        ID3D11DeviceContext*    device_context = nullptr;
        IDXGISwapChain*         swap_chain = nullptr;
        ID3D11RenderTargetView* rtv = nullptr;
        bool                    swap_chain_occluded = false;
        UINT                    resize_w = 0;
        UINT                    resize_h = 0;

        /* ImGui */
        bool imgui_ctx = false;
        bool imgui_win32 = false;
        bool imgui_dx11 = false;

        RsApp::Desc desc;
    };

    AppState g_app; /* 单窗进程一个实例就够；壳不支持多实例并存 */

    void CleanupRenderTarget()
    {
        if (g_app.rtv != nullptr)
        {
            g_app.rtv->Release();
            g_app.rtv = nullptr;
        }
    }

    void CreateRenderTarget()
    {
        ID3D11Texture2D* back_buffer = nullptr;
        if (SUCCEEDED(g_app.swap_chain->GetBuffer(0, IID_PPV_ARGS(&back_buffer))) && back_buffer != nullptr)
        {
            g_app.device->CreateRenderTargetView(back_buffer, nullptr, &g_app.rtv);
            back_buffer->Release();
        }
    }

    bool CreateDeviceD3D(HWND hwnd)
    {
        DXGI_SWAP_CHAIN_DESC sd = {};
        sd.BufferCount = 2;
        sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.BufferDesc.RefreshRate.Numerator = 60;
        sd.BufferDesc.RefreshRate.Denominator = 1;
        sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.OutputWindow = hwnd;
        sd.SampleDesc.Count = 1;
        sd.Windowed = TRUE;
        sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

        const D3D_FEATURE_LEVEL levels[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_0 };
        D3D_FEATURE_LEVEL got = D3D_FEATURE_LEVEL_11_0;
        HRESULT hr = D3D11CreateDeviceAndSwapChain(
            nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
            levels, 2, D3D11_SDK_VERSION, &sd,
            &g_app.swap_chain, &g_app.device, &got, &g_app.device_context);
        if (hr == DXGI_ERROR_UNSUPPORTED) /* 无硬件 GPU 时退 WARP 软渲染 */
        {
            hr = D3D11CreateDeviceAndSwapChain(
                nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0,
                levels, 2, D3D11_SDK_VERSION, &sd,
                &g_app.swap_chain, &g_app.device, &got, &g_app.device_context);
        }
        if (hr != S_OK)
            return false;

        CreateRenderTarget();
        return g_app.rtv != nullptr;
    }

    void CleanupDeviceD3D()
    {
        CleanupRenderTarget();
        if (g_app.swap_chain != nullptr)     { g_app.swap_chain->Release();     g_app.swap_chain = nullptr; }
        if (g_app.device_context != nullptr) { g_app.device_context->Release(); g_app.device_context = nullptr; }
        if (g_app.device != nullptr)         { g_app.device->Release();         g_app.device = nullptr; }
    }

    LRESULT WINAPI WndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
    {
        if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wparam, lparam))
            return 1;

        switch (msg)
        {
        case WM_SIZE:
            if (wparam == SIZE_MINIMIZED)
                return 0;
            g_app.resize_w = (UINT)LOWORD(lparam);
            g_app.resize_h = (UINT)HIWORD(lparam);
            return 0;
        case WM_SYSCOMMAND:
            if ((wparam & 0xfff0) == SC_KEYMENU) /* 禁 ALT 菜单哔声 */
                return 0;
            break;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
        }
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    /* 取 exe 所在目录（字体文件 fonts/ 相对它定位）。 */
    void GetExeDir(wchar_t* out, DWORD cap)
    {
        DWORD n = GetModuleFileNameW(nullptr, out, cap);
        if (n == 0 || n >= cap)
        {
            out[0] = L'\0';
            return;
        }
        for (DWORD i = n; i > 0; --i)
        {
            if (out[i - 1] == L'\\' || out[i - 1] == L'/')
            {
                out[i - 1] = L'\0';
                return;
            }
        }
    }
}

RsApp::Desc RsApp::NormalizeDesc(const Desc& in)
{
    Desc d = in;
    if (d.width <= 0)  d.width = 960;
    if (d.height <= 0) d.height = 640;
    d.center = true; /* v1 一律居中——popup 与 gui 都是单窗应用 */
    return d;
}

HWND RsApp::Hwnd()
{
    return g_app.hwnd;
}

int RsApp::Run(const Desc& desc_in)
{
    Desc desc = NormalizeDesc(desc_in);
    if (desc.title == nullptr || desc.render_frame == nullptr)
        return 2;

    g_app = AppState{};
    g_app.desc = desc;
    g_app.hinst = GetModuleHandleW(nullptr);

    ImGui_ImplWin32_EnableDpiAwareness();
    float dpi_scale = ImGui_ImplWin32_GetDpiScaleForMonitor(
        MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY));

    /* ---- Win32 窗口 ---- */
    _snwprintf_s(g_app.wnd_class, 64, _TRUNCATE, L"RingSealUiBase_%08x", (unsigned)GetCurrentProcessId());

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.style = CS_CLASSDC;
    wc.lpfnWndProc = &WndProc;
    wc.hInstance = g_app.hinst;
    wc.hIcon = desc.icon;
    wc.lpszClassName = g_app.wnd_class;
    if (RegisterClassExW(&wc) == 0)
        return 3;

    /* Win32 窗口样式位（命名为 wnd_style：style 留给 ImGuiStyle，见下方） */
    DWORD wnd_style = desc.resizable ? WS_OVERLAPPEDWINDOW
                                     : (WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX);
    DWORD ex_style = 0;

    int w = (int)(desc.width * dpi_scale);
    int h = (int)(desc.height * dpi_scale);
    RECT wr = { 0, 0, w, h };
    AdjustWindowRectEx(&wr, wnd_style, FALSE, ex_style);
    w = wr.right - wr.left;
    h = wr.bottom - wr.top;

    int x = CW_USEDEFAULT, y = CW_USEDEFAULT;
    if (desc.center)
    {
        int sw = GetSystemMetrics(SM_CXSCREEN);
        int sh = GetSystemMetrics(SM_CYSCREEN);
        x = (sw - w) / 2;
        y = (sh - h) / 2;
    }

    g_app.hwnd = CreateWindowExW(ex_style, wc.lpszClassName, desc.title, wnd_style,
                                 x, y, w, h, nullptr, nullptr, g_app.hinst, nullptr);
    if (g_app.hwnd == nullptr)
    {
        UnregisterClassW(wc.lpszClassName, g_app.hinst);
        return 4;
    }

    /* ---- D3D11 ---- */
    if (!CreateDeviceD3D(g_app.hwnd))
    {
        DestroyWindow(g_app.hwnd);
        UnregisterClassW(wc.lpszClassName, g_app.hinst);
        return 5;
    }

    /* startHidden（popup 常驻形）：起跑不展示，显隐由业务侧自管 */
    if (!desc.startHidden)
    {
        ShowWindow(g_app.hwnd, SW_SHOWDEFAULT);
        UpdateWindow(g_app.hwnd);
    }

    /* ---- ImGui ---- */
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    g_app.imgui_ctx = true;
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr; /* 窗口布局位置不持久化——popup/gui 固定布局 */

    RsTheme::Apply(ImGui::GetStyle());
    ImGuiStyle& style = ImGui::GetStyle();
    style.ScaleAllSizes(dpi_scale);
    style.FontScaleDpi = dpi_scale;

    /* 字体链——失败按初始化失败处理（基线不许裸 ProggyClean 上屏） */
    wchar_t exe_dir[MAX_PATH];
    GetExeDir(exe_dir, MAX_PATH);
    if (!RsFont::LoadDefaultChain(io, exe_dir))
    {
        ImGui::DestroyContext();
        g_app.imgui_ctx = false;
        CleanupDeviceD3D();
        DestroyWindow(g_app.hwnd);
        UnregisterClassW(wc.lpszClassName, g_app.hinst);
        g_app.hwnd = nullptr;
        return 6;
    }

    /* 后端 Init 返回值检查（issue #9 顺手锚）：Init 失败侧不可调对应
     * Shutdown——imgui_win32/imgui_dx11 两旗标只在成功后置位，收尾段的
     * 条件 Shutdown 依赖此不变式。 */
    if (!ImGui_ImplWin32_Init(g_app.hwnd))
    {
        ImGui::DestroyContext();
        g_app.imgui_ctx = false;
        CleanupDeviceD3D();
        DestroyWindow(g_app.hwnd);
        UnregisterClassW(wc.lpszClassName, g_app.hinst);
        g_app.hwnd = nullptr;
        return 7;
    }
    g_app.imgui_win32 = true;
    if (!ImGui_ImplDX11_Init(g_app.device, g_app.device_context))
    {
        ImGui_ImplWin32_Shutdown();
        g_app.imgui_win32 = false;
        ImGui::DestroyContext();
        g_app.imgui_ctx = false;
        CleanupDeviceD3D();
        DestroyWindow(g_app.hwnd);
        UnregisterClassW(wc.lpszClassName, g_app.hinst);
        g_app.hwnd = nullptr;
        return 8;
    }
    g_app.imgui_dx11 = true;

    /* ---- 主循环（帧率不限死：消息泵 + vsync 由 Present 负责节拍）---- */
    bool done = false;
    bool running = true;
    while (!done && running)
    {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
            if (msg.message == WM_QUIT)
                done = true;
        }
        if (done)
            break;

        /* 遮挡（锁屏/最小化到无可见区）时避渲染 */
        if (g_app.swap_chain_occluded &&
            g_app.swap_chain->Present(0, DXGI_PRESENT_TEST) == DXGI_STATUS_OCCLUDED)
        {
            Sleep(10);
            continue;
        }
        g_app.swap_chain_occluded = false;

        /* 窗口尺寸变化：重建交换链缓冲与渲染目标 */
        if (g_app.resize_w != 0 && g_app.resize_h != 0)
        {
            CleanupRenderTarget();
            g_app.swap_chain->ResizeBuffers(0, g_app.resize_w, g_app.resize_h,
                                            DXGI_FORMAT_UNKNOWN, 0);
            g_app.resize_w = g_app.resize_h = 0;
            CreateRenderTarget();
        }

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();

        running = desc.render_frame(desc.user_ptr);

        ImGui::Render();

        /* 清屏色用窗口底色——边框外不留突兀黑边 */
        const ImVec4& bg = RsTheme::Color::WindowBg;
        const float clear[4] = { bg.x * bg.w, bg.y * bg.w, bg.z * bg.w, bg.w };
        g_app.device_context->OMSetRenderTargets(1, &g_app.rtv, nullptr);
        g_app.device_context->ClearRenderTargetView(g_app.rtv, clear);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        UINT sync = desc.vsync ? 1 : 0;
        HRESULT hr = g_app.swap_chain->Present(sync, 0);
        g_app.swap_chain_occluded = (hr == DXGI_STATUS_OCCLUDED);
    }

    /* ---- 逆序清理（每条资源都有对应释放）---- */
    if (g_app.imgui_dx11)   { ImGui_ImplDX11_Shutdown();   g_app.imgui_dx11 = false; }
    if (g_app.imgui_win32)  { ImGui_ImplWin32_Shutdown();  g_app.imgui_win32 = false; }
    if (g_app.imgui_ctx)    { ImGui::DestroyContext();     g_app.imgui_ctx = false; }

    CleanupDeviceD3D();
    DestroyWindow(g_app.hwnd);
    UnregisterClassW(wc.lpszClassName, g_app.hinst);
    g_app.hwnd = nullptr;

    return 0;
}
