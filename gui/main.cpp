/*
 * main.cpp — RingSealGui.exe 最小可编译桩（C++17，Dear ImGui 主界面）。
 * 当前阶段（issue #1）只打印版本即返回；规则增删查、日志与文件夹
 * 访问查看、状态统计、剪贴板开关是后续功能单。
 */

#include <cstdio>

extern "C" {
#include "RsProto.h"
}

#define RS_GUI_VERSION "0.1.0-skeleton"

int main()
{
    std::printf("RingSealGui %s (ui pipe: %s)\n",
                RS_GUI_VERSION,
                RS_UI_PIPE_NAME);
    return 0;
}
