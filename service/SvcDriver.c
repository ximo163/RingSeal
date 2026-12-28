/*
 * SvcDriver.c — 与 RingSeal.sys 的通信口对接（issue #5）。
 *
 * 口的管理与使用分两面：
 *   收/回面（驱动管理线程独占）：FilterConnectCommunicationPort 连口
 *     （失败间隔重连——服务可以先于驱动加载起）→ FilterGetMessage 阻塞收
 *     RS_KERNEL_ASK（同步阻塞调用，fltuser 面无 overlapped 异步收；
 *     停止经 CancelSynchronousIo 取消在途调用收口）→ SvcPopupDispatch
 *     分发 → FilterReplyMessage 回 RS_KERNEL_REPLY。
 *   发送面（SvcDriverSend，多线程共享）：日志拉取/规则同步/统计查询都
 *     经 FilterSendMessage 进内核——临界区把「用口」与「关口/换口」串行化，
 *     关闭不发生在发送半途（重连换口同样在临界区内完成）。
 *
 * 回执契约（与 issue #3 驱动实现对齐）：RS_KERNEL_REPLY.decision 槽直送
 * 弹框六决策 RS_DEC_*——驱动侧 file 面已按六决策域消费（KComm.c 折叠），
 * 两域 1/2 同值相容；服务只做超时/无效值收口，不做动作折叠（契约注释
 * 已在 RsProto.h 对齐成文）。
 *
 * 回执为四种常驻形（ALL 系/TARGET 系）时：落规则 + 内核同步由 SvcRules
 * 一手办（SvcRulesLandDecision 内含持久化与全量同步——v1 全量同步
 * 语义，issue 明定简单正确）。
 */

#include <stdio.h>
#include <string.h>

#include "RsSvc.h"

#include <fltuser.h> /* 须在 windows.h（RsSvc.h 已含）之后：结构头依赖 HANDLE 等 typedef */

/* 重连间隔（毫秒）：未连上驱动时的退避节拍 */
#define RS_DRV_RECONNECT_MS 2000u

/* FilterGetMessage 缓冲：FILTER_MESSAGE_HEADER + RS_KERNEL_ASK 一帧 */
typedef struct RS_ASK_FRAME {
    FILTER_MESSAGE_HEADER header;
    RS_KERNEL_ASK         ask;
} RS_ASK_FRAME;

typedef struct RS_REPLY_FRAME {
    FILTER_REPLY_HEADER header;
    RS_KERNEL_REPLY     reply;
} RS_REPLY_FRAME;

static HANDLE           gPort        = NULL;   /* 当前口句柄（发送面临界区保护） */
static HANDLE           gMgrThread   = NULL;
static CRITICAL_SECTION gPortLock;             /* 发送面与换口/关口的串行化 */
static volatile LONG    gMgrExit     = 0;      /* 管理线程退出势（Stop 置位） */

/* ------------------------------------------------------------------ */
/* 共享发送面。临界区内快照口句柄并整次发送持锁——FilterSendMessage 本身     */
/* 线程安全，但「关口/换口」与「在途发送」之间必须由服务侧串行化：          */
/* 在途发送引用的口被 CloseHandle 后行为未定义（fltmgr 不为用户态口句柄     */
/* 兜底引用计数），持锁发送是唯一干净语义。                                */
/* ------------------------------------------------------------------ */
int
SvcDriverSend(const void *input, DWORD inLen,
              void *output, DWORD outLen, DWORD *bytesReturned)
{
    HRESULT hr;
    DWORD   ret = 0;
    HANDLE  port;
    int     ok  = 0;

    if (bytesReturned != NULL) {
        *bytesReturned = 0;
    }

    EnterCriticalSection(&gPortLock);
    port = gPort;
    if (port != NULL) {
        hr = FilterSendMessage(port, (LPVOID)input, inLen, output, outLen, &ret);
        if (SUCCEEDED(hr)) {
            ok = 1;
            if (bytesReturned != NULL) {
                *bytesReturned = ret;
            }
        }
    }
    LeaveCriticalSection(&gPortLock);
    return ok;
}

int
SvcDriverConnected(void)
{
    int connected;

    EnterCriticalSection(&gPortLock);
    connected = (gPort != NULL);
    LeaveCriticalSection(&gPortLock);
    return connected;
}

/* ------------------------------------------------------------------ */
/* 单条 ask 的处理：分发弹框 → 折叠收口 → FilterReplyMessage。             */
/* 弹框超时/失败按 gDefaultActionSvc 折成 *_ONCE（语义与内核缺省动作        */
/* 同构：服务侧能回执就不把决策让渡给内核回落——两边缺省同源部署）。          */
/* ------------------------------------------------------------------ */
static void
SvcDriverHandleAsk(HANDLE port, const RS_ASK_FRAME *frame)
{
    RS_REPLY_FRAME replyFrame;
    RS_U32         decision;
    HRESULT        hr;

    decision = SvcPopupDispatch(&frame->ask, gAskTimeoutMsSvc);
    if (decision < RS_DEC_ALLOW_ONCE || decision > RS_DEC_BLOCK_TARGET) {
        /* 超时（SvcPopupDispatch 返回 0）或契约外取值：按缺省方向收口。
         * 日志在 Dispatch 内已记超时事件，这里不重复记。 */
        decision = (gDefaultActionSvc == RS_ACTION_BLOCK)
                   ? RS_DEC_BLOCK_ONCE : RS_DEC_ALLOW_ONCE;
    } else {
        SvcLogEvent("svc popup decision serial=%llu decision=%lu",
                    (unsigned long long)frame->ask.serial,
                    (unsigned long)decision);
    }

    /* 常驻形回执落规则（*_ONCE 不落）：持久化 + 内核同步在 SvcRules
     * 一手办。失败不改本次回执——宁重问不错杀（与内核侧取舍同向）。 */
    if (decision == RS_DEC_ALLOW_ALL || decision == RS_DEC_BLOCK_ALL ||
        decision == RS_DEC_ALLOW_TARGET || decision == RS_DEC_BLOCK_TARGET) {
        if (!SvcRulesLandDecision(decision, frame->ask.kind,
                                  (const WCHAR *)frame->ask.process,
                                  (const WCHAR *)frame->ask.target)) {
            SvcLogEvent("svc rule landing failed serial=%llu decision=%lu",
                        (unsigned long long)frame->ask.serial,
                        (unsigned long)decision);
        }
    }

    memset(&replyFrame, 0, sizeof(replyFrame));
    replyFrame.header.Status    = 0; /* STATUS_SUCCESS：回执即答复，无内核态错误语义 */
    replyFrame.header.MessageId = frame->header.MessageId;
    replyFrame.reply.serial     = frame->ask.serial;
    replyFrame.reply.decision   = decision;
    replyFrame.reply.reserved   = 0;

    hr = FilterReplyMessage(port, (PFILTER_REPLY_HEADER)&replyFrame,
                            sizeof(replyFrame));
    if (FAILED(hr)) {
        /* 内核侧多半已超时断开——记录但不升级：内核已按它自己的缺省
         * 动作收口，服务这封回执本就迟到 */
        SvcLogEvent("svc reply failed serial=%llu hr=0x%lx",
                    (unsigned long long)frame->ask.serial,
                    (unsigned long)hr);
    }
}

/* ------------------------------------------------------------------ */
/* 连接一次：成功返回口句柄；失败返回 NULL（调用方退避重连）。              */
/* RS_PORT_NAME 是 ASCII 窄串契约，零扩展成宽串（纯 ASCII 无损）。          */
/* ------------------------------------------------------------------ */
static HANDLE
SvcDriverConnect(void)
{
    WCHAR  wideName[64];
    size_t i;
    HANDLE port = NULL;
    HRESULT hr;

    for (i = 0; i < sizeof(wideName) / sizeof(wideName[0]); i++) {
        wideName[i] = (WCHAR)(unsigned char)RS_PORT_NAME[i];
        if (RS_PORT_NAME[i] == '\0') {
            break;
        }
    }
    wideName[sizeof(wideName) / sizeof(wideName[0]) - 1] = L'\0';

    hr = FilterConnectCommunicationPort(wideName, 0, NULL, 0, NULL, &port);
    if (FAILED(hr)) {
        return NULL;
    }
    return port;
}

/* 换口：临界区内关闭旧口、装新口（发送面在途引用被串行化隔离） */
static void
SvcDriverInstallPort(HANDLE port)
{
    EnterCriticalSection(&gPortLock);
    if (gPort != NULL) {
        CloseHandle(gPort);
    }
    gPort = port;
    LeaveCriticalSection(&gPortLock);
}

/* ------------------------------------------------------------------ */
/* 收消息循环（已连接态）：FilterGetMessage 是同步阻塞调用（fltuser 面     */
/* 不支持 overlapped 异步收——通信口句柄非 FILE_FLAG_OVERLAPPED 打开，      */
/* 微软与用户态滤波文档的既定模式就是专用线程阻塞收）。停止语义：           */
/* SvcDriverStop 经 CancelSynchronousIo 取消本线程的在途调用，             */
/* FilterGetMessage 以 ERROR_OPERATION_ABORTED 失败收口——线程不死等、       */
/* 主线程 join 有界。                                                     */
/* 返回 0 = 连接已断（调用方重连）；返回 1 = stop 退出势。                  */
/* ------------------------------------------------------------------ */
static int
SvcDriverRecvLoop(HANDLE port)
{
    int stop   = 0;
    int broken = 0;

    while (!stop && !broken &&
           WaitForSingleObject(gStopEvent, 0) == WAIT_TIMEOUT && !gMgrExit) {
        RS_ASK_FRAME frame;
        HRESULT      hr;

        memset(&frame, 0, sizeof(frame));
        hr = FilterGetMessage(port, &frame.header, sizeof(frame), NULL);
        if (SUCCEEDED(hr)) {
            SvcDriverHandleAsk(port, &frame);
            continue;
        }

        /* 失败分流：取消/停止语义 → 退出势；其余（口断、驱动卸载）→ 重连 */
        if (hr == HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED) ||
            gMgrExit ||
            WaitForSingleObject(gStopEvent, 0) == WAIT_OBJECT_0) {
            stop = 1;
        } else {
            broken = 1;
        }
    }
    return stop ? 1 : 0;
}

/* ------------------------------------------------------------------ */
/* 驱动管理线程主函数：连接（重连退避）→ 收 loop → 断线重来；连接成功的     */
/* 首次做规则全量同步（规则在驱动未连期间的变更由这一手补齐）。              */
/* ------------------------------------------------------------------ */
static DWORD WINAPI
SvcDriverMgrMain(LPVOID param)
{
    int firstConnectLogged = 0;

    (void)param;

    while (WaitForSingleObject(gStopEvent, 0) == WAIT_TIMEOUT && !gMgrExit) {
        HANDLE port = SvcDriverConnect();

        if (port == NULL) {
            if (firstConnectLogged) {
                SvcLogEvent("svc driver reconnect pending");
            }
            /* 退避等待可被打断：WaitForSingleObject 语义自带 stop 灵敏 */
            if (WaitForSingleObject(gStopEvent, RS_DRV_RECONNECT_MS) == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }

        SvcLogEvent("svc driver connected");
        firstConnectLogged = 1;

        /* 连上的首次同步：服务启动早于驱动时，启动加载的规则在此入内核；
         * 断线重连后内核态规则表随驱动卸载已空，同样需要全量补 */
        if (!SvcRulesSyncToKernel()) {
            SvcLogEvent("svc initial rules sync incomplete");
        }

        SvcDriverInstallPort(port);
        if (SvcDriverRecvLoop(port)) {
            break; /* stop 退出势：口句柄留给 Stop 路径统一关 */
        }

        /* 连接已断：摘口（临界区内，发送面在途引用已排尽） */
        EnterCriticalSection(&gPortLock);
        if (gPort == port) {
            gPort = NULL;
        }
        LeaveCriticalSection(&gPortLock);
        CloseHandle(port);
        SvcLogEvent("svc driver disconnected");
    }
    return 0;
}

int
SvcDriverStart(void)
{
    InitializeCriticalSection(&gPortLock);
    gMgrExit = 0;

    gMgrThread = CreateThread(NULL, 0, SvcDriverMgrMain, NULL, 0, NULL);
    if (gMgrThread == NULL) {
        DeleteCriticalSection(&gPortLock);
        return 0;
    }
    return 1;
}

void
SvcDriverStop(void)
{
    HANDLE port;

    if (gMgrThread == NULL) {
        return;
    }

    InterlockedExchange(&gMgrExit, 1);

    /* FilterGetMessage 是同步阻塞调用（无 overlapped 面）：停它靠
     * CancelSynchronousIo 取消在途调用——线程以 ERROR_OPERATION_ABORTED
     * 收口。管理线程也可能正处于弹框分发等待（SvcPopupDispatch 内的
     * overlapped 读写——那些 IO 在弹框管上不在本线程的同步面上，
     * 切片复查 gStopEvent 自行收口）或退避等待，两路都有界。 */
    CancelSynchronousIo(gMgrThread);
    WaitForSingleObject(gMgrThread, 15000); /* 超时兜底防主线程卡死 */
    CloseHandle(gMgrThread);
    gMgrThread = NULL;

    /* 管理线程已尽，口句柄无并发引用——直接收 */
    EnterCriticalSection(&gPortLock);
    port = gPort;
    gPort = NULL;
    LeaveCriticalSection(&gPortLock);
    if (port != NULL) {
        CloseHandle(port);
    }

    DeleteCriticalSection(&gPortLock);
}
