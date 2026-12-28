/*
 * GuiPipe.h — RingSealGui 内部声明中心（主界面进程，C++17）。
 *
 * 模块划分（issue #10；管道线程化改造 issue #36）：
 *   GuiPipe.cpp  — \\.\pipe\RingSealUi 行协议客户端：连接 + 逐词请求/响应
 *                  收发 + 每词一结果结构。**后台管道线程模型**（issue #36）：
 *                  UI 线程经 Submit 异步入队、Poll/Take 按帧消费，管道
 *                  I/O（含服务离线时的退避连接窗）全部在专属工作线程，
 *                  UI 帧内零阻塞——线程/交接/退出全链成文于实现头注；
 *   GuiRules.cpp — 规则页：拉取快照 + 表格渲染 + 新增子窗口表单 + 删除选中
 *                  + 进程过滤框；
 *   GuiLogs.cpp  — 日志页：拉取最近 200 条 + 表格渲染 + 进程过滤（「查看
 *                  指定软件在访问哪些文件夹」的落点）+ 刷新微动效；
 *   GuiMain.cpp  — 入口 + 壳参数 + 顶栏（状态灯/统计四数）+ 页面切换 +
 *                  底栏剪贴板开关 + 后台自动刷新编排。
 *
 * 线协议契约成文于 common/RsProto.h 尾部「UI 管道行协议」一节——本头
 * 是进程内部的模块界面，不改契约一字。
 */

#pragma once

#include <windows.h>

#include <string>
#include <vector>

extern "C" {
#include "RsProto.h"
}

namespace GuiPipe
{
    /* ---- 请求结果结构（每词一型）--------------------------------------
     * ok=false 时 error 为错误原因（服务端 ERR 行文本或本地连接错）；
     * 各字段仅 ok=true 时有义。 */

    struct StatusResult
    {
        bool   ok = false;
        bool   driverConnected = false;
        RS_U32 rulesCount = 0;
        RS_U64 fileAsks = 0;
        RS_U64 fileBlocked = 0;
        RS_U64 netAsks = 0;
        RS_U64 netBlocked = 0;
        std::string error;
    };

    struct RuleRow
    {
        RS_U64      serial = 0;
        RS_U32      action = 0;   /* RS_ACTION_* */
        RS_U32      kind = 0;     /* RS_KIND_* */
        RS_U32      flags = 0;    /* 0 / RS_RULE_PREFIX / RS_RULE_WILDCARD */
        std::string process;      /* UTF-8（服务侧已转） */
        std::string target;
    };

    struct RulesResult
    {
        bool ok = false;
        std::vector<RuleRow> rows;
        std::string error;
    };

    struct LogRow
    {
        RS_U64      serial = 0;
        RS_U64      time = 0;     /* Unix epoch 秒（服务侧已换算墙钟——契约注释
                                     细化成文于 RsProto.h LOG 词条，格式化落点
                                     见 GuiLogs 头注） */
        RS_U32      pid = 0;
        RS_U32      kind = 0;
        RS_U32      op = 0;
        RS_U32      action = 0;
        std::string process;
        std::string target;
    };

    struct LogsResult
    {
        bool ok = false;
        std::vector<LogRow> rows;
        std::string error;
    };

    struct SimpleResult
    {
        bool ok = false;   /* true=服务端回 OK / status 应答解析成功 */
        int  clipOn = -1;  /* 仅 QueryClip 用：1/0；其余 -1 */
        std::string error;
    };

    /* 剪贴板访问记录行（issue #40，CLIP_LOG 词条）：time 为 Unix epoch
     * 秒（与 LOG 同口径，服务侧墙钟化）；isCtrlV 区分两类行——
     * false=writer（写入者，process/pid 为写入进程）、true=ctrlv
     * （用户按键放行粘贴，process/pid 为粘贴目标进程）。 */
    struct ClipLogRow
    {
        RS_U64      time = 0;
        bool        isCtrlV = false;
        RS_U32      pid = 0;
        std::string process;      /* UTF-8；不可考为空串 */
    };

    struct ClipLogResult
    {
        bool ok = false;
        std::vector<ClipLogRow> rows;
        std::string error;
    };

    /* 内建剪贴板槽位行（issue #40，CLIP_VIEW 词条）：idx 为环内序位
     * （0 最老）；time 为入环时刻（Unix epoch 秒）；writer 为写入者
     * 映像（UTF-8，不可考为空串）。文本本体不上桌（契约）。 */
    struct ClipViewRow
    {
        RS_U32      idx = 0;
        RS_U64      time = 0;
        RS_U32      pid = 0;
        std::string writer;
    };

    struct ClipViewResult
    {
        bool ok = false;
        std::vector<ClipViewRow> rows;
        std::string error;
    };

    /* ---- 异步请求面（issue #36：UI 线程零管道 I/O）--------------------
     * 用法三段式：Submit 入队（立即返回）→ 后续帧 PollReady 探完成 →
     * Take 取走结果（拷贝出槽 + 还槽，无需显式释放）。
     * 一词型一专槽、同词型在飞最多一条（调用方在飞位把守；重复提交
     * 返回 slot=-1 拒收）；不同词型可并发在飞，管道线程串行执行
     * （与服务端「一次一个连接」模型咬合）。
     *
     * kind 参数是 GuiPipe.cpp 内部枚举的 int 投影（头文件不暴露枚举
     * 定义——调用方只用逐词 Submit 包装，不直触 kind）。 */
    struct PendingResult
    {
        int slot = -1;  /* >=0 槽位（即词型）；-1 未入队（同词型前发未取走
                           或参数非法）；-2 线程未起跑（伪槽，PollReady
                           立即 true，TakeXxx 出错误文） */
    };

    PendingResult SubmitRequest(int kind, const char* request);
    bool          PollReady(PendingResult p);
    void          ReleaseSlot(PendingResult p); /* Take 内部已含还槽——显式
                                                   调用仅防呆锚，正常无需直触 */

    /* 逐词提交（UI 线程拼装请求行 + 本地校验，传输在管道线程） */
    PendingResult SubmitFetchStatus();
    PendingResult SubmitFetchRules();
    PendingResult SubmitFetchLogs(unsigned count); /* count 钳到 256（契约上限） */

    /* 增规则：action 取 RS_ACTION_*；kind 取 RS_KIND_*；flags 取
     * 0 / RS_RULE_PREFIX / RS_RULE_WILDCARD。process/target 为 UTF-8
     * 输入框原文——契约「无转义层」纪律在 GuiRules 表单侧先把住
     * （拒收含 \t 的输入），本层只做忠实转发。参数非法返回 slot=-1
     * 的 PendingResult（未入队）。 */
    PendingResult SubmitAddRule(RS_U32 action, RS_U32 kind,
                                const char* processUtf8, const char* targetUtf8,
                                RS_U32 flags);

    PendingResult SubmitDeleteRule(RS_U64 serial);

    /* 剪贴板：开关与状态查询 */
    PendingResult SubmitSetClip(bool on);
    PendingResult SubmitQueryClip();

    /* 剪贴板查看面（issue #40）：访问记录（count 钳到 256，契约上限）
     * 与内建剪贴板槽位。 */
    PendingResult SubmitFetchClipLog(unsigned count);
    PendingResult SubmitFetchClipView();

    /* 结果取回：PollReady 为真后调用，按提交的词取对应型（错型取回的
     * 是空结构——调用方按自己提交的字典序配对，实现侧不做型别记账）。 */
    StatusResult   TakeStatus(PendingResult p);
    RulesResult    TakeRules(PendingResult p);
    LogsResult     TakeLogs(PendingResult p);
    SimpleResult   TakeSimple(PendingResult p);
    ClipLogResult  TakeClipLog(PendingResult p);
    ClipViewResult TakeClipView(PendingResult p);

    /* 连接势：上次请求的连接健康（STATUS 心跳刷新）。仅作指示灯参考——
     * 真连接状态以最近一次请求结果为准。 */
    bool LastRequestOk();

    /* 线程生命周期：进程退出前调用一次——置退出标志、事件唤醒、join
     * （4 秒兜底 + TerminateThread 末态强制）。RsApp 主循环结束后调用；
     * 不调用直接 ExitProcess 也无泄漏（句柄随进程收场），但失去
     * 「在飞请求干净收尾」的机会，常驻线程铁律要求显式路径。 */
    void Shutdown();
}

/* ------------------------------------------------------------------ */
/* GuiRules — 规则页（GuiMain 页签内调用）                                */
/* ------------------------------------------------------------------ */

namespace GuiRules
{
    /* 渲染一页：拉取/展示规则表、过滤框、新增/删除操作。pipesDirty
     * 出参：本帧发生过增删操作时置 true——GuiMain 用它来提前下一次
     * STATUS 心跳（rulesCount 立即翻新）。 */
    void RenderPage(bool* pipesDirty);

    /* 状态失效（服务重连后/首轮）：下次 RenderPage 强制重拉。 */
    void Invalidate();
}

/* ------------------------------------------------------------------ */
/* GuiLogs — 日志页（GuiMain 页签内调用）                                 */
/* ------------------------------------------------------------------ */

namespace GuiLogs
{
    /* 渲染一页：最近 200 条拉取、进程过滤、刷新按钮微动效。 */
    void RenderPage();

    /* 状态失效：下次 RenderPage 强制重拉。 */
    void Invalidate();
}

/* ------------------------------------------------------------------ */
/* GuiClip — 剪贴板查看面双子窗（issue #40，GuiMain 底栏入口触发）         */
/* ------------------------------------------------------------------ */

namespace GuiClip
{
    /* 每帧渲染双子窗（在各自 show 位为真时）：showLog 对应访问记录
     * （CLIP_LOG），showView 对应内建剪贴板槽位（CLIP_VIEW）。bool*
     * 直传 ImGui p_open——点 X 关窗当帧写回 false。 */
    void RenderWindows(bool* showLog, bool* showView);

    /* 快照失效（服务重连后——上线沿调用）：两窗下次渲染重拉。 */
    void InvalidateWindows();
}
