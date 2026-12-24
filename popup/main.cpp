/*
 * main.cpp — RingSealPop.exe 最小可编译桩（C++17，Dear ImGui 弹框）。
 * 当前阶段（issue #1）只打印版本即返回；ImGui 待决弹框（六决策）
 * 与服务管道回执是后续功能单。
 */

#include <cstdio>

extern "C" {
#include "RsProto.h"
}

#define RS_POP_VERSION "0.1.0-skeleton"

int main()
{
    std::printf("RingSealPop %s (decisions %u..%u)\n",
                RS_POP_VERSION,
                (unsigned int)RS_DEC_ALLOW_ONCE,
                (unsigned int)RS_DEC_BLOCK_TARGET);
    return 0;
}
