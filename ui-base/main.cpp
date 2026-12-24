/*
 * main.cpp — ui-base 冒烟工程最小桩（C++17）。
 * 当前阶段（issue #1）只保证 CI 引用的工程存在并可编译；
 * DX11 壳、RsTheme 风格基线、字体/图标加载是 #11 vendoring 之后的活。
 */

#include <cstdio>

#include <windows.h>

extern "C" {
#include "RsProto.h"
}

#define RS_UIBASE_VERSION "0.1.0-skeleton"

/* 窗口子系统工程：链接器入口是 wWinMain 而非 main——骨架阶段
 * 无窗口无控制台，打印仅作符号引用占位（#11 vendoring 后由
 * DX11 壳取代本入口主体）。 */
int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance,
                    PWSTR lpCmdLine, int nCmdShow)
{
    (void)hInstance;
    (void)hPrevInstance;
    (void)lpCmdLine;
    (void)nCmdShow;

    std::printf("RingSealUiSmoke %s (process cap %u, target cap %u)\n",
                RS_UIBASE_VERSION,
                (unsigned int)RS_PROCESS_MAX,
                (unsigned int)RS_TARGET_MAX);
    return 0;
}
