/*
 * main.cpp — ui-base 冒烟工程（issue #11 验收面）。
 *
 * vendored 代码没有消费者就没人验它编译——本工程就是那个消费者：
 * 构造 RsApp 壳（Win32+D3D11+imgui 接线）、初始化 RsTheme/RsFont、
 * 渲染一帧空场景即退出。运行级 smoke；CI 只编译不运行（windows runner
 * 无显示终端也无法验证渲染，验收以编译绿为准）。
 *
 * 运行行为：启动后立即申请退出（首帧渲染回调返回 false），正常机器上
 * 进程秒退；这验证了壳的完整生命周期——初始化→帧渲染→逆序清理。
 */

#include <cstdio>

#include <windows.h>

#include "imgui.h"

#include "RsApp.h"
#include "RsTheme.h"

namespace
{
    bool SmokeFrame(void*)
    {
        /* 空场景：一帧即退。留一个 Text 是验证字体链真的加载成功——
         * 字体失败时 RsApp::Run 在初始化阶段就返回非 0 了，到不了这里。 */
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(ImVec2(320, 120));
        ImGui::Begin("RingSealUiSmoke", nullptr,
                     ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse);
        ImGui::TextUnformatted("ui-base smoke frame");
        ImGui::End();
        return false; /* 渲染一帧即退出 */
    }
}

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance,
                    PWSTR lpCmdLine, int nCmdShow)
{
    (void)hInstance;
    (void)hPrevInstance;
    (void)lpCmdLine;
    (void)nCmdShow;

    RsApp::Desc desc = {};
    desc.title = L"RingSealUiSmoke";
    desc.width = 320;
    desc.height = 120;
    desc.resizable = false;
    /* vsync 不置位——冒烟顺带验 Desc::vsync 的结构默认（= true） */
    desc.render_frame = &SmokeFrame;

    int rc = RsApp::Run(desc);
    /* 打印走 stderr——Windows 子系统下控制台不存在时也不阻塞 */
    std::fprintf(stderr, "RingSealUiSmoke exit: %d\n", rc);
    return rc;
}
