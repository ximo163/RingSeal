/*
 * RsApp.h — DX11 壳与 ImGui 主循环（ui-base 的承载件）。
 *
 * popup 与 gui 各自的 main 只给窗口参数与渲染回调，壳负责：
 *   - Win32 窗口创建（DPI aware）、D3D11 设备/交换链、渲染目标；
 *   - ImGui 上下文 + win32/dx11 后端接线 + RsTheme 应用 + RsFont 加载；
 *   - 主循环（帧率不限死，vsync 默认开），窗口缩放/遮挡的交换链管理；
 *   - 退出路径与全部资源的清理（每条错误分支都有清理）。
 *
 * 用法（参见 ui-base/main.cpp 冒烟）：
 *   RsApp::Desc desc;
 *   desc.title = L"RingSeal";
 *   desc.width = 1280; desc.height = 800;
 *   desc.render_frame = &MyFrame;   // 每帧回调，内写 ImGui 控件
 *   return RsApp::Run(desc);
 */

#pragma once

#include <windows.h>

namespace RsApp
{
    /* 每帧渲染回调：在 ImGui::NewFrame 之后、Render 之前调用。
     * user 为 Desc::user_ptr 原样透传。返回 false 请求退出主循环。 */
    using RenderFrameFn = bool (*)(void* user);

    struct Desc
    {
        const wchar_t* title;        /* 窗口标题（必填） */
        int            width;        /* 逻辑像素（乘 DPI 缩放前） */
        int            height;
        bool           resizable;    /* false=固定尺寸（popup 用） */
        bool           center;       /* 居中到主屏 */
        bool           vsync = true; /* 默认开（issue 基线"vsync 默认开"的结构默认；显式置 false 被尊重）。帧率不限死指 CPU 侧不休眠节流 */
        bool           startHidden = false; /* true=起跑不 ShowWindow（popup 常驻形：
                                     无待决时窗口隐藏、消息泵照跑；显隐由业务侧
                                     经 Hwnd() + ShowWindow 自管） */
        RenderFrameFn  render_frame; /* 每帧回调（必填） */
        void*          user_ptr;
        HICON          icon;         /* 可空 */
    };

    /* 构造壳、跑主循环、退出时清理全部资源。
     * 返回进程退出码：0 正常；非 0 为初始化失败（窗口/设备/字体）。
     * 失败时已申请的资源在本函数内清理完毕，调用方无需兜底。 */
    int Run(const Desc& desc);

    /* 壳窗口句柄：Run 进入主循环后非空，Run 未起跑/已返回时为 NULL。
     * 业务侧用它做 Win32 层操作（popup 的 HWND_TOPMOST 置顶、
     * ShowWindow 显隐——issue #9 原文「Win32 层 SetWindowPos，壳窗口
     * 参数」）。 */
    HWND Hwnd();

    /* 初始化参数归一化：填默认（width/height 0 时给默认窗口尺寸等）。 */
    Desc NormalizeDesc(const Desc& in);
}
