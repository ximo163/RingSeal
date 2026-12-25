/*
 * GuiPipe.h — RingSealGui 内部声明中心（主界面进程，C++17）。
 *
 * 模块划分（issue #10）：
 *   GuiPipe.cpp  — \\.\pipe\RingSealUi 行协议客户端：连接 + 逐词请求/响应
 *                  收发 + 每词一结果结构，UI 线程独占调用（单线程模型，
 *                  成文见实现头注）；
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

    /* ---- 请求面（同步，UI 线程独占；毫秒级响应，契约语义成文于实现）----
     * 任一请求在执行中若发现未连接会先尝试重连一次（服务的「一次一个
     * 连接」模型下，gui 掉线后服务已回到监听态）。重连失败结果
     * ok=false、error 注原因。 */

    StatusResult FetchStatus();
    RulesResult  FetchRules();
    LogsResult   FetchLogs(unsigned count);  /* count 钳到 256（契约上限） */

    /* 增规则：action 取 RS_ACTION_*；kind 取 RS_KIND_*；flags 取
     * 0 / RS_RULE_PREFIX / RS_RULE_WILDCARD。process/target 为 UTF-8
     * 输入框原文——契约「无转义层」纪律在 GuiRules 表单侧先把住
     * （拒收含 \t 的输入），本层只做忠实转发。 */
    SimpleResult AddRule(RS_U32 action, RS_U32 kind,
                         const char* processUtf8, const char* targetUtf8,
                         RS_U32 flags);

    SimpleResult DeleteRule(RS_U64 serial);

    /* 剪贴板：开关与状态查询 */
    SimpleResult SetClip(bool on);
    SimpleResult QueryClip();

    /* 连接势：上次请求的连接健康（STATUS 心跳刷新）。仅作指示灯参考——
     * 真连接状态以最近一次请求结果为准。 */
    bool LastRequestOk();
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
