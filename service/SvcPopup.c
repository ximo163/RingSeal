/*
 * SvcPopup.c — 弹框进程管理与 \\.\pipe\RingSealPopup 管道（issue #5；
 * issue #6 重构帧接收面）。
 *
 * 线程模型（issue #6 重构成文）：连接态下读取线程一条——帧到达不再限
 * 分发窗口内：CLIP_EVENT 在弹框常驻期任意时刻到来（Ctrl+V/剪贴板变更
 * 是常驻事件面，钩子宿主的存在理由就是全程无待决时也在岗）。服务只在
 * 分发窗口内读管的旧形会丢事件、更会因帧流错位把事件帧当 DECISION
 * 消费——两路都是病态，读取线程是唯一的干净语义：
 *   DECISION 帧  → 按 serial 投递到分发等待位（SvcPopupDispatch 在
 *                  驱动管理线程内切片等）；
 *   CLIP_EVENT 帧 → 即收即转 SvcClipReportEvent（递入面零阻塞，事件
 *                  槽按「最近一次」合并——SvcClip.c 成文）；
 *   其余/未知帧  → 忽略（前向兼容方向，与弹框侧同取舍）。
 *
 * 状态机：未连接 →（有 ask 到达）拉起弹框进程 + 建管实例等连接 + 等
 * REGISTER → 已连接（读取线程收帧；逐 ask 复用同一连接）。读写失败/
 * 超时/对端异常即弃管回未连接——「popup 断开后有新 ask 再拉起」
 * （issue 原话）。断管时读取线程先散（关管让它阻塞读失败退出），
 * 在途分发按超时收口——内核超时兜底保证语义不悬。
 *
 * CLIP_MODE 推送：接管开关变更经 SvcPopupNotifyClipMode 写出；弹框上线
 * REGISTER 时服务补推当前值（弹框常驻开关的唯一事实源是服务经管道
 * 告知——RsProto.h 契约段成文）。
 *
 * 会话 0 限制（issue 明文成文）：v1 用普通 CreateProcess——服务跑
 * SYSTEM（会话 0），弹框进程落在会话 0 的不可见桌面，交互用户看不见。
 * 真机上须以 CreateProcessAsUser 形向活动会话拉起（须先枚举活动会话
 * token），该改造留待真机调试单；本模块边界为此保持干净——拉起点只有
 * SvcPopupSpawn 一处。
 *
 * 二进制消息面：管是 PIPE_TYPE_MESSAGE（读端按消息边界收），
 * RS_POP_MESSAGE 定长一帧——写整帧读整帧，不组包不拆包。
 */

#include <stdio.h>
#include <string.h>
#include <wchar.h> /* wcscat_s/wcsrchr 的文档头是 wchar.h——显式包含，
                     * 不依赖传递链 */

#include "RsSvc.h"

/* 等弹框连接 + 注册的窗口（毫秒）：进程拉起 + ImGui 初始化 + 连管注册的
 * 宽限；超时按本次分发失败处理 */
#define RS_POP_CONNECT_WAIT_MS 10000u
/* 等待切片：周期复查 stop 事件 */
#define RS_POP_WAIT_SLICE_MS   200u

static HANDLE gPopupPipe    = NULL;  /* 当前已连管实例（NULL = 未连接） */
static HANDLE gPopupProcess = NULL;  /* 弹框进程句柄（NULL = 未拉起/已退） */
static int    gPopupReady   = 0;

/* 连接态的共享与保护：
 *   gPipeLock   — 管句柄/就绪位/读取线程生命周期的串行化：弃管、
 *                 Uninit、连接态换装都经它（锁内只翻共享位不跑 IO）。
 *   gPipeWriteLock — 写面帧边界锁：分发 ASK 与 CLIP_MODE 推送不在线上
 *                 交错（PIPE_TYPE_MESSAGE 的帧完整性 = 一次整帧写不
 *                 被另一写者切开；overlapped 写挂起期间锁不放——切开
 *                 即对端帧裂，协议病态）。
 *   gReadThread — 连接态读取线程（弃管/收尾时 join）。 */
static CRITICAL_SECTION gPipeLock;
static int              gPipeLockInit = 0;
static CRITICAL_SECTION gPipeWriteLock;
static int              gPipeWriteLockInit = 0;
static HANDLE           gReadThread   = NULL;
static volatile LONG    gReadExit     = 0;

/* 分发等待位（读取线程 → 分发线程的投递槽）：临界区保护 + 手动复位
 * 事件通知（事件等免 200ms 粒度惩罚——内核在等服务回执，切片粒度
 * 直接吃进 ask 总时延）。
 * v1 分发串行（弹框本就是串行 UI——SvcPopupDispatch 同时至多一个在
 * 等）：单槽足够。两路到达都正确（竞态成文见 Dispatch 头注）：
 *   投递时 gDecWaiting 命中 → 填决策 + 置事件；
 *   投递时无等待位 → serial 记进 gDecArrivedSerial——分发侧置位前先
 *   查这枚「提前到达」。 */
static CRITICAL_SECTION gDecLock;
static int              gDecLockInit = 0;
static HANDLE           gDecEvent = NULL;
static int              gDecWaiting   = 0;
static RS_U64           gDecWaitSerial = 0;
static int              gDecArrived   = 0;
static RS_U64           gDecArrivedSerial = 0;
static RS_U32           gDecDecision  = 0;

/* ------------------------------------------------------------------ */
/* 弹框可执行路径：与服务同目录的 RingSealPop.exe。失败返回 0。            */
/* ------------------------------------------------------------------ */
static int
SvcPopupPath(WCHAR *out, DWORD capChars)
{
    WCHAR *slash;
    DWORD  n;

    n = GetModuleFileNameW(NULL, out, capChars);
    if (n == 0 || n >= capChars) {
        return 0;
    }
    slash = wcsrchr(out, L'\\');
    if (slash == NULL) {
        return 0;
    }
    slash[1] = L'\0';
    if (wcscat_s(out, capChars, L"RingSealPop.exe") != 0) {
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* 拉起弹框进程（v1 限制见文件头注）。已拉起且进程活着时不重复拉。           */
/* ------------------------------------------------------------------ */
static int
SvcPopupSpawn(void)
{
    WCHAR                 path[MAX_PATH];
    STARTUPINFOW          si;
    PROCESS_INFORMATION   pi;
    DWORD                 waitRc;

    /* 进程活着：不重复拉起（断管≠进程死——重连由既有进程或下轮新进程
     * 完成；进程退出的检测靠 WaitForSingleObject 0 毫秒探） */
    if (gPopupProcess != NULL) {
        waitRc = WaitForSingleObject(gPopupProcess, 0);
        if (waitRc == WAIT_TIMEOUT) {
            return 1; /* 活着 */
        }
        /* 已退出：收句柄重拉 */
        CloseHandle(gPopupProcess);
        gPopupProcess = NULL;
    }

    if (!SvcPopupPath(path, MAX_PATH)) {
        SvcLogEvent("svc popup path resolve failed");
        return 0;
    }

    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    memset(&pi, 0, sizeof(pi));

    if (!CreateProcessW(path, NULL, NULL, NULL, FALSE,
                        CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        SvcLogEvent("svc popup spawn failed err=%lu", GetLastError());
        return 0;
    }
    CloseHandle(pi.hThread); /* 线程句柄无用即收；进程句柄留着探活 */
    gPopupProcess = pi.hProcess;
    SvcLogEvent("svc popup spawned pid=%lu", pi.dwProcessId);
    return 1;
}

/* ------------------------------------------------------------------ */
/* 整帧同步写（锁内调用——帧边界靠写不交错保持）：overlapped 管上等时写，    */
/* deadlineMs 内完成返回 1。失败/超时/stop 返回 0。                         */
/* ------------------------------------------------------------------ */
static int
SvcPopupWriteFrame(HANDLE pipe, HANDLE ioEvent,
                   const RS_POP_MESSAGE *frame, ULONG deadlineMs)
{
    OVERLAPPED ovl;
    DWORD      bytes = 0;
    DWORD      err;
    DWORD      waited = 0;
    DWORD      waitRc;

    ResetEvent(ioEvent);
    memset(&ovl, 0, sizeof(ovl));
    ovl.hEvent = ioEvent;

    if (WriteFile(pipe, frame, sizeof(*frame), &bytes, &ovl)) {
        return 1;
    }
    err = GetLastError();
    if (err != ERROR_IO_PENDING) {
        return 0;
    }
    for (;;) {
        waitRc = WaitForSingleObject(ioEvent, RS_POP_WAIT_SLICE_MS);
        if (waitRc == WAIT_OBJECT_0) {
            return GetOverlappedResult(pipe, &ovl, &bytes, FALSE) ? 1 : 0;
        }
        if (waitRc != WAIT_TIMEOUT) {
            return 0;
        }
        if (WaitForSingleObject(gStopEvent, 0) == WAIT_OBJECT_0) {
            CancelIo(pipe);
            (void)GetOverlappedResult(pipe, &ovl, &bytes, TRUE);
            return 0;
        }
        waited += RS_POP_WAIT_SLICE_MS;
        if (waited >= deadlineMs) {
            CancelIo(pipe);
            (void)GetOverlappedResult(pipe, &ovl, &bytes, TRUE);
            return 0;
        }
    }
}

/* ------------------------------------------------------------------ */
/* 读取线程（连接态）：阻塞读整帧——同步管句柄（服务侧 overlapped 只对          */
/* 连接期/写面用；读面用阻塞 + 弃管时关管收口，语义最简）。帧分流成文于        */
/* 文件头注。读到病态帧（短读/帧裂）按断管处理——协议病态不猜。              */
/* ------------------------------------------------------------------ */
typedef struct RS_POP_READ_CTX {
    HANDLE pipe;
} RS_POP_READ_CTX;

static DWORD WINAPI
SvcPopupReadMain(LPVOID param)
{
    RS_POP_READ_CTX *ctx = (RS_POP_READ_CTX *)param;
    HANDLE           pipe = ctx->pipe;

    HeapFree(GetProcessHeap(), 0, ctx);
    ctx = NULL;

    while (!gReadExit && WaitForSingleObject(gStopEvent, 0) == WAIT_TIMEOUT) {
        RS_POP_MESSAGE frame;
        DWORD          bytes = 0;
        BOOL           readOk;

        memset(&frame, 0, sizeof(frame));
        readOk = ReadFile(pipe, &frame, sizeof(frame), &bytes, NULL);
        if (!readOk) {
            /* 服务关管（弃管/收尾）/弹框退出——统一收口：断管语义由
             * 弃管路径成文，本线程只退出（不再动共享状态——管生命
             * 周期是 gPipeLock 持锁者的地盘） */
            break;
        }
        if (bytes != sizeof(frame)) {
            /* 尺寸不符 = 帧内结构对不上（对端不是按本契约构建的
             * 弹框——版本错配/仿冒）。PIPE_TYPE_MESSAGE 保证帧边界
             * 不裂，本帧丢弃后续帧仍可正确切齐；但尺寸错配说明协议
             * 语义已不可信——记日志后断管比带病服务干净。读线程
             * 不持锁（头注成文）——走「置退出势 + 报日志」让分发/
             * 推送路径的写面失败自然收口。 */
            SvcLogEvent("svc popup frame size mismatch got=%lu want=%lu - protocol breach",
                        (unsigned long)bytes, (unsigned long)sizeof(frame));
            break;
        }

        switch (frame.msgType) {
        case RS_POP_DECISION:
            EnterCriticalSection(&gDecLock);
            if (gDecWaiting && frame.serial == gDecWaitSerial) {
                gDecDecision = frame.decision;
                gDecArrived  = 1;
                gDecArrivedSerial = frame.serial;
            } else if (!gDecArrived) {
                /* 提前到达（竞态成文见 Dispatch 头注）：ASK 已写出、
                 * 弹框回得快——分发侧置位前先查这枚。serial 不符的
                 * 迟到/错序回执不进槽（丢弃——服务串行分发，错序只
                 * 可能来自病态弹框；v1 不升级，超时路径会收口） */
                gDecDecision      = frame.decision;
                gDecArrived       = 1;
                gDecArrivedSerial = frame.serial;
            }
            LeaveCriticalSection(&gDecLock);
            if (gDecEvent != NULL) {
                SetEvent(gDecEvent);
            }
            break;
        case RS_POP_CLIP_EVENT:
            SvcClipReportEvent(&frame);
            break;
        default:
            /* REGISTER 重到/未知帧：忽略（前向兼容方向） */
            break;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 弃管：断管 → join 读取线程 → 清共享位。分发失败/超时、推送失败、收尾       */
/* 共用。次序成文：                                                      */
/*   1. gPipeLock 内快照管柄并清 gPopupPipe/gPopupReady（此后不再有新       */
/*      写面起手——快照到 NULL 即知管已死）；                               */
/*   2. 锁外持 gPipeWriteLock 排尽在途写（写面可能正挂 overlapped——          */
/*      排尽才关管，关管不发生在写半途）；                                 */
/*   3. Disconnect + CloseHandle（读取线程的阻塞读失败退出）→ join 读取      */
/*      线程（读取线程不触碰两锁，无死锁）。                                */
/* ------------------------------------------------------------------ */
static void
SvcPopupDropPipe(void)
{
    HANDLE pipe;
    HANDLE reader;

    EnterCriticalSection(&gPipeLock);
    pipe        = gPopupPipe;
    reader      = gReadThread;
    gPopupPipe  = NULL;
    gReadThread = NULL;
    gPopupReady = 0;
    LeaveCriticalSection(&gPipeLock);

    EnterCriticalSection(&gPipeWriteLock);
    if (pipe != NULL) {
        /* 关管让读取线程的阻塞 ReadFile 失败退出——同步读唤不醒，
         * 必须动句柄本身（与弹框侧 PopPipe::Stop 同取舍）。先
         * Disconnect 让对端阻塞读也失败退出。 */
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
    }
    LeaveCriticalSection(&gPipeWriteLock);

    if (reader != NULL) {
        InterlockedExchange(&gReadExit, 1);
        WaitForSingleObject(reader, 3000);
        CloseHandle(reader);
    }
}

/* ------------------------------------------------------------------ */
/* 建实例 + 等连接 + 等 REGISTER + 起读取线程 + 补推 CLIP_MODE。全程可被      */
/* 打断（stop 事件切片复查）。成功返回 1 且连接态就位；失败/中断返回 0       */
/* （管已清理）。                                                           */
/* ------------------------------------------------------------------ */
static int
SvcPopupConnect(void)
{
    HANDLE       pipe = NULL;
    HANDLE       connEvent = NULL;
    HANDLE       reader = NULL;
    OVERLAPPED   ovl;
    RS_POP_MESSAGE reg;
    DWORD        bytes;
    int          ok = 0;
    int          connected = 0;
    DWORD        waited;
    DWORD        waitRc;
    DWORD        err;
    RS_POP_READ_CTX *ctx = NULL;

    pipe = CreateNamedPipeW(
        L"\\\\.\\pipe\\RingSealPopup",
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
        1,                      /* 一次一个弹框实例 */
        sizeof(RS_POP_MESSAGE),
        sizeof(RS_POP_MESSAGE),
        0,
        NULL);
    if (pipe == INVALID_HANDLE_VALUE) {
        SvcLogEvent("svc popup pipe create failed err=%lu", GetLastError());
        return 0;
    }

    connEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (connEvent == NULL) {
        CloseHandle(pipe);
        return 0;
    }

    memset(&ovl, 0, sizeof(ovl));
    ovl.hEvent = connEvent;

    if (!ConnectNamedPipe(pipe, &ovl)) {
        err = GetLastError();
        if (err == ERROR_PIPE_CONNECTED) {
            connected = 1;
        } else if (err != ERROR_IO_PENDING) {
            SvcLogEvent("svc popup pipe connect err=%lu", err);
            goto cleanup;
        }
    } else {
        connected = 1; /* 罕见同步成功 */
    }

    /* 等连接（CONNECT_WAIT 窗口内，切片复查 stop） */
    waited = 0;
    while (!connected) {
        waitRc = WaitForSingleObject(connEvent, RS_POP_WAIT_SLICE_MS);
        if (waitRc == WAIT_OBJECT_0) {
            if (GetOverlappedResult(pipe, &ovl, &bytes, FALSE)) {
                connected = 1;
            } else {
                goto cleanup;
            }
            break;
        }
        if (waitRc != WAIT_TIMEOUT) {
            goto cleanup;
        }
        if (WaitForSingleObject(gStopEvent, 0) == WAIT_OBJECT_0) {
            goto cleanup;
        }
        waited += RS_POP_WAIT_SLICE_MS;
        if (waited >= RS_POP_CONNECT_WAIT_MS) {
            SvcLogEvent("svc popup connect timeout");
            goto cleanup;
        }
    }

    /* 等 REGISTER 首帧（overlapped 切片等——连接期的读面不在读取线程，
     * 读取线程从注册确认之后才接管读面，两阶段读面无重叠） */
    waited = 0;
    for (;;) {
        DWORD readRc = 0;

        ResetEvent(connEvent);
        memset(&ovl, 0, sizeof(ovl));
        ovl.hEvent = connEvent;
        memset(&reg, 0, sizeof(reg));

        if (ReadFile(pipe, &reg, sizeof(reg), &bytes, &ovl)) {
            readRc = 1;
        } else {
            err = GetLastError();
            if (err != ERROR_IO_PENDING) {
                goto cleanup;
            }
            /* 切片等在途读 */
            for (;;) {
                waitRc = WaitForSingleObject(connEvent, RS_POP_WAIT_SLICE_MS);
                if (waitRc == WAIT_OBJECT_0) {
                    if (!GetOverlappedResult(pipe, &ovl, &bytes, FALSE)) {
                        goto cleanup;
                    }
                    readRc = 1;
                    break;
                }
                if (waitRc != WAIT_TIMEOUT) {
                    goto cleanup;
                }
                if (WaitForSingleObject(gStopEvent, 0) == WAIT_OBJECT_0) {
                    CancelIo(pipe);
                    (void)GetOverlappedResult(pipe, &ovl, &bytes, TRUE);
                    goto cleanup;
                }
                waited += RS_POP_WAIT_SLICE_MS;
                if (waited >= RS_POP_CONNECT_WAIT_MS) {
                    CancelIo(pipe);
                    (void)GetOverlappedResult(pipe, &ovl, &bytes, TRUE);
                    SvcLogEvent("svc popup register timeout");
                    goto cleanup;
                }
            }
        }
        if (!readRc) {
            goto cleanup;
        }

        if (bytes >= sizeof(RS_U32) && reg.msgType == RS_POP_REGISTER) {
            ok = 1;
            break;
        }
        /* 非注册帧：协议病态——弹框首帧必须是 REGISTER，不猜 */
        SvcLogEvent("svc popup first frame not register");
        goto cleanup;
    }

    if (ok) {
        /* 起读取线程接管读面（CLIP_EVENT 常驻事件面的承载者） */
        ctx = (RS_POP_READ_CTX *)HeapAlloc(GetProcessHeap(), 0, sizeof(*ctx));
        if (ctx == NULL) {
            goto cleanup;
        }
        ctx->pipe = pipe;
        InterlockedExchange(&gReadExit, 0);
        reader = CreateThread(NULL, 0, SvcPopupReadMain, ctx, 0, NULL);
        if (reader == NULL) {
            HeapFree(GetProcessHeap(), 0, ctx);
            ctx = NULL;
            goto cleanup;
        }
        ctx = NULL; /* 所有权已移交读取线程 */

        EnterCriticalSection(&gPipeLock);
        gPopupPipe  = pipe;
        gReadThread = reader;
        gPopupReady = 1;
        LeaveCriticalSection(&gPipeLock);

        CloseHandle(connEvent);
        SvcLogEvent("svc popup connected");

        /* 补推当前接管开关（弹框常驻开关事实源——上线即知）。
         * 注意：SvcPopupNotifyClipMode 自带 gPipeLock——此时已出锁。 */
        (void)SvcPopupNotifyClipMode((RS_U32)SvcClipStatus());
        return 1;
    }

cleanup:
    if (ctx != NULL) {
        HeapFree(GetProcessHeap(), 0, ctx);
    }
    if (reader != NULL) {
        /* 理论上不会到这（读取线程一起即入连接态）；防御性清理 */
        InterlockedExchange(&gReadExit, 1);
        CloseHandle(pipe);
        WaitForSingleObject(reader, 2000);
        CloseHandle(reader);
        pipe = NULL;
    }
    if (pipe != NULL) {
        CancelIo(pipe);
        CloseHandle(pipe);
    }
    CloseHandle(connEvent);
    return 0;
}

int
SvcPopupInit(void)
{
    gPopupPipe    = NULL;
    gPopupProcess = NULL;
    gPopupReady   = 0;
    gReadThread   = NULL;
    if (!gPipeLockInit) {
        InitializeCriticalSection(&gPipeLock);
        gPipeLockInit = 1;
    }
    if (!gPipeWriteLockInit) {
        InitializeCriticalSection(&gPipeWriteLock);
        gPipeWriteLockInit = 1;
    }
    if (!gDecLockInit) {
        InitializeCriticalSection(&gDecLock);
        gDecLockInit = 1;
    }
    if (gDecEvent == NULL) {
        /* 手动复位事件：读取线程投递即置；分发侧消费即清（生命周期
         * 随进程——模块静态事件不建不销，服务进程内唯一实例） */
        gDecEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (gDecEvent == NULL) {
            return 0;
        }
    }
    return 1;
}

void
SvcPopupUninit(void)
{
    SvcPopupDropPipe();
    if (gPopupProcess != NULL) {
        CloseHandle(gPopupProcess); /* 不杀进程：服务退出弹框读管失败自退 */
        gPopupProcess = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* CLIP_MODE 推送：写面锁内整帧写出（帧边界纪律同分发——推送与 ASK 不在        */
/* 线上交错）。写面排他但管柄快照后本地用：弃管路径同样先排尽写面锁再关管，   */
/* 「在途写引用已死管」的病态面不存在。失败弃管返回 0。                        */
/* ------------------------------------------------------------------ */
int
SvcPopupNotifyClipMode(RS_U32 mode)
{
    RS_POP_MESSAGE frame;
    HANDLE         ioEvent = NULL;
    HANDLE         pipe = NULL;
    int            ok = 0;

    memset(&frame, 0, sizeof(frame));
    frame.msgType  = RS_POP_CLIP_MODE;
    frame.clipMode = mode ? 1u : 0u;

    EnterCriticalSection(&gPipeLock);
    if (gPopupReady) {
        pipe = gPopupPipe;
    }
    LeaveCriticalSection(&gPipeLock);

    if (pipe == NULL) {
        return 0; /* 未连接：不动作——上线 REGISTER 路径会补推当前值 */
    }

    ioEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (ioEvent == NULL) {
        return 0;
    }

    EnterCriticalSection(&gPipeWriteLock);
    /* 双重确认：写面锁拿到时管可能刚被弃（快照后）——pipe 柄已关。
     * 重新核对共享位：快照与现值一致才写（不一致 = 管已换/已弃，
     * 柄所有权不在快照者手里——不写）。 */
    EnterCriticalSection(&gPipeLock);
    if (gPopupPipe != pipe || !gPopupReady) {
        pipe = NULL;
    }
    LeaveCriticalSection(&gPipeLock);

    if (pipe != NULL &&
        SvcPopupWriteFrame(pipe, ioEvent, &frame, RS_POP_CONNECT_WAIT_MS)) {
        ok = 1;
    }
    LeaveCriticalSection(&gPipeWriteLock);

    CloseHandle(ioEvent);

    if (!ok && pipe != NULL) {
        /* 推送失败：弹框不知道开关——常驻语义全错，弃管让
         * 下个 ask 重拉（重连后 REGISTER 路径会补推） */
        SvcLogEvent("svc popup clip-mode push failed, dropping pipe");
        SvcPopupDropPipe();
    }
    return ok;
}

/* ------------------------------------------------------------------ */
/* 分发一次待决（issue 核心路径）。成功返回 RS_DEC_* 六选一；超时/失败       */
/* 返回 0。串行化由调用方保证（只有驱动管理线程调它——弹框本就是串行 UI）。  */
/* 决策的等待不再直接读管（读取线程独占读面）：写 ASK → 检查已到达位 →        */
/* 置等待位 → 事件等投递。                                                 */
/*                                                                      */
/* 竞态成文（投递可在置位前/后到达两路都正确）：                            */
/*   读取线程投递时若尚无等待位——serial 记住在 gDecArrived（带 serial）；    */
/*   分发侧后置位时先查「serial 相符的已到达」——命中即消费不再等；          */
/*   未命中照常置位等——事件驱动（gDecEvent 手动复位：读取线程投递即置）      */
/*   无 200ms 粒度惩罚（20s 窗等满决定内核时序边）。                        */
/* ------------------------------------------------------------------ */
RS_U32
SvcPopupDispatch(const RS_KERNEL_ASK *ask, ULONG timeoutMs)
{
    HANDLE         ioEvent = NULL;
    RS_POP_MESSAGE frame;
    HANDLE         pipe = NULL;
    RS_U32         decision = 0;
    int            broken = 0;
    int            writeOk = 0;
    DWORD          waitRc;
    DWORD          sliceStart;

    if (ask == NULL) {
        return 0;
    }

    /* 未连接则拉起 + 等注册（含进程已死重拉、管被弃重连两路） */
    EnterCriticalSection(&gPipeLock);
    if (!gPopupReady) {
        LeaveCriticalSection(&gPipeLock);
        if (!SvcPopupSpawn()) {
            return 0;
        }
        if (!SvcPopupConnect()) {
            return 0;
        }
    } else {
        LeaveCriticalSection(&gPipeLock);
    }

    ioEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (ioEvent == NULL) {
        return 0;
    }

    /* 派发 ASK 帧：ask 原样内嵌（契约结构直拷，不做二次转换）。
     * 写面锁排他（CLIP_MODE 推送不切开本帧）；快照管柄 + 双重确认
     * 语义与推送面同文（SvcPopupNotifyClipMode 注）。 */
    memset(&frame, 0, sizeof(frame));
    frame.msgType = RS_POP_ASK;
    frame.serial  = ask->serial;
    memcpy(&frame.ask, ask, sizeof(*ask));

    EnterCriticalSection(&gPipeLock);
    if (gPopupReady) {
        pipe = gPopupPipe;
    }
    LeaveCriticalSection(&gPipeLock);

    if (pipe == NULL) {
        CloseHandle(ioEvent);
        return 0; /* 连接在探活与派发间断了 */
    }

    EnterCriticalSection(&gPipeWriteLock);
    EnterCriticalSection(&gPipeLock);
    if (gPopupPipe != pipe || !gPopupReady) {
        pipe = NULL;
    }
    LeaveCriticalSection(&gPipeLock);

    if (pipe != NULL) {
        writeOk = SvcPopupWriteFrame(pipe, ioEvent, &frame, timeoutMs);
    }
    LeaveCriticalSection(&gPipeWriteLock);

    if (!writeOk) {
        if (pipe != NULL) {
            SvcLogEvent("svc popup ask write failed serial=%llu",
                        (unsigned long long)ask->serial);
            SvcPopupDropPipe();
        }
        CloseHandle(ioEvent);
        return 0;
    }

    /* 置等待位 + 查「serial 相符的已到达」（竞态成文见头注） */
    EnterCriticalSection(&gDecLock);
    if (gDecArrived && gDecArrivedSerial == ask->serial) {
        decision      = gDecDecision;
        gDecArrived   = 0;
    } else {
        /* 前次分发的残渍（serial 不符的迟到回执）清掉再置位——槽位
         * 一次一义 */
        gDecArrived      = 0;
        gDecArrivedSerial = 0;
        gDecWaiting      = 1;
        gDecWaitSerial   = ask->serial;
        gDecDecision     = 0;
        ResetEvent(gDecEvent);
    }
    LeaveCriticalSection(&gDecLock);

    /* 事件等投递：同一超时窗口从派发起点计（写耗时已吃进去一部分，
     * 偏保守方向——服务先收口总好于内核先超时）。管被弃（断开）
     * 提前收口。 */
    sliceStart = GetTickCount();
    while (decision == 0 && !broken &&
           (DWORD)(GetTickCount() - sliceStart) < timeoutMs) {
        DWORD sliceLeft = timeoutMs - (DWORD)(GetTickCount() - sliceStart);

        if (sliceLeft > RS_POP_WAIT_SLICE_MS) {
            sliceLeft = RS_POP_WAIT_SLICE_MS;
        }

        waitRc = WaitForSingleObject(gDecEvent, sliceLeft);
        if (waitRc == WAIT_OBJECT_0) {
            EnterCriticalSection(&gDecLock);
            if (gDecArrived && gDecArrivedSerial == ask->serial) {
                decision    = gDecDecision;
                gDecArrived = 0;
            }
            if (!gDecArrived) {
                ResetEvent(gDecEvent); /* 事件残留不清会影响下轮切片 */
            }
            LeaveCriticalSection(&gDecLock);
            if (decision != 0) {
                break;
            }
        }

        if (WaitForSingleObject(gStopEvent, 0) == WAIT_OBJECT_0) {
            break;
        }

        /* 断管检测：管没了 = 回执永不到——提前按超时收口 */
        EnterCriticalSection(&gPipeLock);
        if (!gPopupReady) {
            broken = 1;
        }
        LeaveCriticalSection(&gPipeLock);
    }

    /* 清等待位（到达/超时/断开同路——槽位不留给下一次错序） */
    EnterCriticalSection(&gDecLock);
    gDecWaiting = 0;
    LeaveCriticalSection(&gDecLock);

    if (decision == 0 && !broken &&
        WaitForSingleObject(gStopEvent, 0) != WAIT_OBJECT_0) {
        SvcLogEvent("svc popup decision timeout serial=%llu",
                    (unsigned long long)ask->serial);
        /* 超时即弃管：弹框可能僵死——回执迟到无意义，下个 ask 重拉
         * （issue 明定语义：读写失败/超时即弃管） */
        SvcPopupDropPipe();
    }

    CloseHandle(ioEvent);
    return decision;
}
