/*
 * main.cpp — ui-base 冒烟工程最小桩（C++17）。
 * 当前阶段（issue #1）只保证 CI 引用的工程存在并可编译；
 * DX11 壳、RsTheme 风格基线、字体/图标加载是 #11 vendoring 之后的活。
 */

#include <cstdio>

extern "C" {
#include "RsProto.h"
}

#define RS_UIBASE_VERSION "0.1.0-skeleton"

int main()
{
    std::printf("RingSealUiSmoke %s (process cap %u, target cap %u)\n",
                RS_UIBASE_VERSION,
                (unsigned int)RS_PROCESS_MAX,
                (unsigned int)RS_TARGET_MAX);
    return 0;
}
