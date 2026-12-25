/*
 * SvcPopup.c — 弹框进程管理与 \\.\pipe\RingSealPopup 管道（issue #5）。
 *
 * 无自有线程：分发全程在调用线程（驱动管理线程）内同步完成。
 * 状态机：未连接 →（有 ask 到达）拉起弹框进程 + 建管实例等连接 + 等
 * REGISTER → 已连接（逐 ask 复用：写 RS_POP_ASK / 等 RS_POP_DECISION）。
 * 读写失败/超时/对端异常即弃管回未连接——「popup 断开后有新 ask 再拉起」
 * （issue 原话）。
 *
 * 会话 0 限制（issue 明文成文）：v1 用普通 CreateProcess——服务跑
 * SYSTEM（会话 0），弹框进程落在会话 0 的不可见桌面，交互用户看不见。
 * 真机上须以 CreateProcessAsUser 形向活动会话拉起（须先枚举活动会话
 * token），该改造留待真机调试单；本模块边界为此保持干净——拉起点只有
 * SvcPopupSpawn 一处。
 *
 * 二进制消息面：管是字节流式（PIPE_TYPE_MESSAGE 读端按消息边界收），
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
/* 管实例生命周期                                                       */
/* ------------------------------------------------------------------ */
static void
SvcPopupClosePipe(void)
{
    if (gPopupPipe != NULL) {
        /* 对端若在阻塞读，Disconnect 让它失败退出；随后关柄 */
        DisconnectNamedPipe(gPopupPipe);
        CloseHandle(gPopupPipe);
        gPopupPipe = NULL;
    }
    gPopupReady = 0;
}

/* 建实例 + 等连接 + 等 REGISTER。全程可被打断（stop 事件切片复查）。
 * 成功返回 1 且 gPopupPipe/gPopupReady 就位；失败/中断返回 0（管已清理）。 */
static int
SvcPopupConnect(void)
{
    HANDLE       pipe = NULL;
    HANDLE       connEvent = NULL;
    OVERLAPPED   ovl;
    RS_POP_MESSAGE reg;
    DWORD        bytes;
    int          ok = 0;
    int          connected = 0;
    DWORD        waited;
    DWORD        waitRc;
    DWORD        err;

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

    /* 等 REGISTER 首帧（同步读——管已连，读窗口同 CONNECT_WAIT 余额；
     * 为简单用 overlapped 同款切片等） */
    waited = 0;
    for (;;) {
        DWORD readRc;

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
        gPopupPipe  = pipe;
        gPopupReady = 1;
        CloseHandle(connEvent);
        SvcLogEvent("svc popup connected");
        return 1;
    }

cleanup:
    CancelIo(pipe);
    CloseHandle(connEvent);
    CloseHandle(pipe);
    return 0;
}

/* ------------------------------------------------------------------ */
/* 整帧同步写/读（overlapped 管上的等时读写）：deadlineMs 内完成返回 1，    */
/* 超时/失败/stop 返回 0。调用方持管期间无并发（分发单线程），帧边界由      */
/* PIPE_TYPE_MESSAGE 保持。                                              */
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

static int
SvcPopupReadFrame(HANDLE pipe, HANDLE ioEvent,
                  RS_POP_MESSAGE *frame, ULONG deadlineMs)
{
    OVERLAPPED ovl;
    DWORD      bytes = 0;
    DWORD      err;
    DWORD      waited = 0;
    DWORD      waitRc;

    ResetEvent(ioEvent);
    memset(&ovl, 0, sizeof(ovl));
    ovl.hEvent = ioEvent;
    memset(frame, 0, sizeof(*frame));

    if (ReadFile(pipe, frame, sizeof(*frame), &bytes, &ovl)) {
        return bytes == sizeof(*frame) ? 1 : 0;
    }
    err = GetLastError();
    if (err != ERROR_IO_PENDING) {
        return 0;
    }
    for (;;) {
        waitRc = WaitForSingleObject(ioEvent, RS_POP_WAIT_SLICE_MS);
        if (waitRc == WAIT_OBJECT_0) {
            if (!GetOverlappedResult(pipe, &ovl, &bytes, FALSE)) {
                return 0;
            }
            /* 消息模式整帧读：短读即对端没按契约发整帧——按失败处理 */
            return bytes == sizeof(*frame) ? 1 : 0;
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

int
SvcPopupInit(void)
{
    gPopupPipe    = NULL;
    gPopupProcess = NULL;
    gPopupReady   = 0;
    return 1;
}

void
SvcPopupUninit(void)
{
    SvcPopupClosePipe();
    if (gPopupProcess != NULL) {
        CloseHandle(gPopupProcess); /* 不杀进程：服务退出弹框读管失败自退 */
        gPopupProcess = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* 分发一次待决（issue 核心路径）。成功返回 RS_DEC_* 六选一；超时/失败       */
/* 返回 0。串行化由调用方保证（只有驱动管理线程调它——弹框本就是串行 UI）。  */
/* ------------------------------------------------------------------ */
RS_U32
SvcPopupDispatch(const RS_KERNEL_ASK *ask, ULONG timeoutMs)
{
    HANDLE         ioEvent = NULL;
    RS_POP_MESSAGE frame;
    RS_U32         decision = 0;

    if (ask == NULL) {
        return 0;
    }

    /* 未连接则拉起 + 等注册（含进程已死重拉、管被弃重连两路） */
    if (!gPopupReady) {
        if (!SvcPopupSpawn()) {
            return 0;
        }
        if (!SvcPopupConnect()) {
            return 0;
        }
    }

    ioEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (ioEvent == NULL) {
        return 0;
    }

    /* 派发 ASK 帧：ask 原样内嵌（契约结构直拷，不做二次转换） */
    memset(&frame, 0, sizeof(frame));
    frame.msgType = RS_POP_ASK;
    frame.serial  = ask->serial;
    memcpy(&frame.ask, ask, sizeof(*ask));

    if (!SvcPopupWriteFrame(gPopupPipe, ioEvent, &frame, timeoutMs)) {
        SvcLogEvent("svc popup ask write failed serial=%llu",
                    (unsigned long long)ask->serial);
        goto broken;
    }

    /* 等 DECISION 帧：同一超时窗口从派发起点计（写耗时已吃进去一部分，
     * 偏保守方向——服务先收口总好于内核先超时） */
    if (!SvcPopupReadFrame(gPopupPipe, ioEvent, &frame, timeoutMs)) {
        SvcLogEvent("svc popup decision timeout serial=%llu",
                    (unsigned long long)ask->serial);
        goto broken;
    }

    if (frame.msgType != RS_POP_DECISION || frame.serial != ask->serial) {
        /* 错序/串号不符：弹框协议病态——弃管不按它的决策走 */
        SvcLogEvent("svc popup decision mismatch serial=%llu",
                    (unsigned long long)ask->serial);
        goto broken;
    }

    decision = frame.decision;
    CloseHandle(ioEvent);
    return decision;

broken:
    CloseHandle(ioEvent);
    SvcPopupClosePipe(); /* 弃管：下个 ask 重新拉起（issue 明定语义） */
    return 0;
}
