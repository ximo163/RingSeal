/*
 * PopPipe.h — RingSealPop 内部声明中心（弹框进程，C++17）。
 *
 * 模块划分（issue #9）：
 *   PopPipe.cpp — \\.\pipe\RingSealPopup 管道客户端：连接 + REGISTER 报到 +
 *                 读取线程（入队 ASK / 记录 CLIP_MODE）+ DECISION/CLIP_EVENT
 *                 写面。FIFO 队列与断开标志也在此——「队列在管道读取线程」
 *                 （issue 原文）的承载件；
 *   PopUi.cpp   — 待决窗口渲染（Dear ImGui）：信息卡片 + 六按钮 + 倒计时
 *                 进度条，风格只认 RsTheme；
 *   PopHook.cpp — 常驻钩子宿主：WH_KEYBOARD_LL + AddClipboardFormatListener，
 *                 事件经 PopPipe 报服务；
 *   PopMain.cpp — 单实例、模式判定、生命周期编排（默认/常驻/死亡值守）。
 *
 * 协议契约成文于 common/RsProto.h（RS_POP_* 消息族）——本头是进程内部的
 * 模块界面，不是线协议。
 */

#pragma once

#include <windows.h>

extern "C" {
#include "RsProto.h"
}

/* ------------------------------------------------------------------ */
/* PopPipe — 管道客户端与待决队列                                        */
/*                                                                      */
/* 线程模型：读取线程一条（阻塞读整帧）；UI 线程（main）经 TryPopPending    */
/* 出队；钩子线程经 SendClipEvent 写面。写面内临界区串行化——DECISION 与     */
/* CLIP_EVENT 不在线上交错。断线检测两路：读取线程阻塞读失败 + 写面         */
/* WriteFile 失败，共置同一断开标志。                                     */
/* ------------------------------------------------------------------ */

namespace PopPipe
{
    /* 连接管道 + REGISTER + 拉起读取线程。成功返回 true；
     * 失败（服务不可达/协议被拒/线程起不来）返回 false——调用方按退出处理
     * （服务的语义是「弹框断开后有新 ask 再拉起」，重连不由弹框侧发起）。 */
    bool Start();

    /* 置位断线 + 关管（唤醒阻塞读）+ join 读取线程。幂等。 */
    void Stop();

    /* 服务断开势：读取线程收 EOF/失败或写面失败后置位。 */
    bool IsDisconnected();

    /* 出队一条待决：队列空返回 false；有则抄出 ask 返回 true。
     * UI 一次处理一条——下一条在当前条回执后才出队（PopMain 编排）。 */
    bool TryPopPending(RS_KERNEL_ASK* out);

    /* 回执一次决策：写 RS_POP_DECISION 帧（serial 对应原询问，decision
     * 取 RS_DEC_* 六选一）。写失败置断开势。 */
    void SendDecision(RS_U64 serial, RS_U32 decision);

    /* 剪贴板事件上报（PopHook 调用）：写 RS_POP_CLIP_EVENT 帧。
     * ownerPid/eventKind/reserved/processImage 走帧内追加槽位
     * （RsProto.h 契约扩展段，只加不改）。写失败置断开势。 */
    void SendClipEvent(RS_U32 ownerPid, RS_U32 eventKind, RS_U32 reserved,
                       const RS_WCHAR* processImage);

    /* Ctrl+V 事件上报（issue #6）：PopHook 判定成立（VK_V + Ctrl +
     * 非注入合成键）后调用，目标前台进程的身份在此随帧——服务侧无法
     * 反查（按键瞬间的前台转瞬即逝，会话 0 也够不着用户会话桌面）。
     * pid/image 不可考传 0/NULL。写失败置断开势。 */
    void SendCtrlVEvent(RS_U32 vk, RS_U32 targetPid, const RS_WCHAR* targetImage);

    /* 剪贴板变更事件上报（issue #6 扩形）：写入者身份 + 文本数据本体
     * （可为 NULL——超 RS_CLIP_TEXT_MAX 或非文本格式时按元信息口径）。
     * 写失败置断开势。 */
    void SendChangeEvent(RS_U32 ownerPid, const RS_WCHAR* ownerImage,
                         const RS_WCHAR* textBody);

    /* 最近一次 RS_POP_CLIP_MODE 的取值（0=接管关 1=接管开）；未收到过
     * 按 0。PopMain 的常驻判定唯一事实源。 */
    RS_U32 ClipMode();

    /* 读取线程累计收到的服务帧数（ASK/CLIP_MODE 都计）：PopMain 的启动
     * 宽限判据——0 表示服务还什么都没来得及说，此时「无待决且接管关」
     * 不是真满足，只是消息没到。 */
    RS_U32 FramesSeen();
}

/* ------------------------------------------------------------------ */
/* PopUi — 待决帧渲染（在 RsApp 的 render_frame 回调内调用）               */
/* ------------------------------------------------------------------ */

namespace PopUi
{
    /* 新待决登场：清倒计时时钟、淡入进度等瞬态，抄录 ask。
     * 须在帧回调外（PopMain 出队处）先调——帧内只做渲染。 */
    void BeginAsk(const RS_KERNEL_ASK& ask);

    /* 渲染一帧。返回 RS_DEC_*（1..6）表示用户已点选或倒计时到 0 的
     * 默认决策（RS_DEC_ALLOW_ONCE——与内核超时行为一致，注释见实现）；
     * 返回 0 表示仍待决。 */
    RS_U32 RenderFrame();

    /* 卡片内容自登场以来的淡入进度（0..1，PopMain 协调窗口置顶时机用）。 */
    float AppearProgress();
}

/* ------------------------------------------------------------------ */
/* PopHook — 常驻钩子宿主                                                  */
/*                                                                      */
/* 钩子为什么住在这里（issue #9 原话成文）：会话 0 的服务收不到用户会话的     */
/* 输入与剪贴板消息，WH_KEYBOARD_LL 的回调在「安装了钩子的线程」的上下文      */
/* 里执行、剪贴板变更通知投递到「调用 AddClipboardFormatListener 的窗口」     */
/* ——两者都必须由用户会话内的进程承担，弹框是唯一住在用户会话的组件。        */
/*                                                                      */
/* issue #6 语义落定：Ctrl+V 判定（VK_V + Ctrl 按下 + LLMHF_INJECTED         */
/* 合成按键一律忽略）在弹框侧收口；剪贴板变更事件带写入者与（文本时）          */
/* 数据本体；服务遮蔽写（含 RingSealClip 标记格式的剪贴板）不回环上报。       */
/* ------------------------------------------------------------------ */

namespace PopHook
{
    /* 起钩子线程（WH_KEYBOARD_LL + 消息泵 + 隐藏辅助窗收剪贴板变更）。
     * 成功返回 true；线程创建失败返回 false（常驻模式按致命处理）。 */
    bool Start();

    /* 投递退出 + 卸钩 + 关辅助窗 + join。幂等。 */
    void Stop();
}
