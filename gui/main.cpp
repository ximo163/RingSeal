/*
 * main.cpp — RingSealGui.exe 最小可编译桩（C++17，Dear ImGui 主界面）。
 * 当前阶段（issue #1）只打印版本即返回；规则增删查、日志与文件夹
 * 访问查看、状态统计、剪贴板开关是后续功能单。
 */

#include <cstdio>

#include <windows.h>

extern "C" {
#include "RsProto.h"
}

#define RS_GUI_VERSION "0.1.0-skeleton"

/* 窗口子系统工程：链接器入口是 wWinMain 而非 main——骨架阶段
 * 无窗口无控制台，打印仅作符号引用占位。 */
int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance,
                    PWSTR lpCmdLine, int nCmdShow)
{
    (void)hInstance;
    (void)hPrevInstance;
    (void)lpCmdLine;
    (void)nCmdShow;

    std::printf("RingSealGui %s (ui pipe: %s)\n",
                RS_GUI_VERSION,
                RS_UI_PIPE_NAME);
    return 0;
}
