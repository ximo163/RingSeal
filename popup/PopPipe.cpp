/*
 * PopPipe.cpp — 管道客户端：连接 \\.\pipe\RingSealPopup、REGISTER 报到、
 * 读取线程收帧、写面回执。
 *
 * 帧边界：服务端管是 PIPE_TYPE_MESSAGE（SvcPopup.c），客户端写整帧读整帧，
 * RS_POP_MESSAGE 定长一帧，不组包不拆包。
 *
 * 「多个待决排队依次弹……队列在管道读取线程」（issue #9 原文）：读取线程
 * 把 ASK 帧抄进 FIFO（临界区保护），UI 线程经 TryPopPending 出队——读取
 * 线程不阻塞在 UI 上，服务连写多帧也不丢。
 *
 * 清理纪律：Start 失败逆序释放已拿到的每一件；Stop 幂等。
 */

#include "PopPipe.h"

#include <cstring>

namespace
{
    /* 定长宽域抄录：RS_WCHAR 恒 16 位定宽，按容量截断保 NUL——
     * 映像路径/文本本体超长宁可截断不可越界（契约铁律）。 */
    void CopyWide(RS_WCHAR* dst, unsigned capChars, const RS_WCHAR* src)
    {
        unsigned n = 0;
        if (src != NULL)
        {
            for (; n + 1 < capChars && src[n] != 0; ++n)
                dst[n] = src[n];
        }
        dst[n] = 0;
    }

    /* 待决 FIFO 容量：服务串行分发（SvcPopupDispatch 一出一进），正常深度
     * 为 0–1；队列只兜「服务抢先连写」的瞬时尖峰。满则弃帧置断开——
     * 与其静默积压让内核全部超时，不如按断线重拉（服务语义支持）。 */
    constexpr unsigned kQueueCap = 32u;

    HANDLE gPipe       = NULL;
    HANDLE gReadThread = NULL;
    /* 手动复位事件：置位=断线势。用事件而非裸 volatile——写面线程与
     * 读取线程共置、UI 线程轮询，事件的内核语义本身就是全栅栏。 */
    HANDLE gDeadEvent  = NULL;

    CRITICAL_SECTION gQueueLock;
    bool             gQueueLockInit = false;
    RS_KERNEL_ASK    gQueue[kQueueCap];
    unsigned         gQHead = 0; /* 出队位 */
    unsigned         gQTail = 0; /* 入队位 */
    unsigned         gQSize = 0;

    CRITICAL_SECTION gWriteLock;
    bool             gWriteLockInit = false;

    volatile LONG gClipMode = 0; /* 0/1；LONG 对齐 Interlocked 语义 */
    volatile LONG gFramesSeen = 0; /* 读取线程累计收到的帧数（启动宽限判据） */

    void MarkDead()
    {
        if (gDeadEvent != NULL)
            SetEvent(gDeadEvent);
    }

    bool IsDead()
    {
        return gDeadEvent != NULL &&
               WaitForSingleObject(gDeadEvent, 0) == WAIT_OBJECT_0;
    }

    /* 写整帧（临界区串行化）：PIPE_TYPE_MESSAGE 一写一帧。
     * 管是服务侧 overlapped 建的双工管——客户端句柄同步写即可，
     * 服务侧读端自带超时切片；本地写缓冲小帧瞬时拷贝，不会久阻。 */
    bool WriteFrame(const RS_POP_MESSAGE* frame)
    {
        if (gPipe == NULL || IsDead())
            return false;

        EnterCriticalSection(&gWriteLock);
        DWORD written = 0;
        BOOL ok = WriteFile(gPipe, frame, sizeof(*frame), &written, NULL);
        LeaveCriticalSection(&gWriteLock);

        if (!ok || written != sizeof(*frame))
        {
            MarkDead();
            return false;
        }
        return true;
    }

    /* 队列入队（读取线程上下文）：满返回 false。 */
    bool QueuePush(const RS_KERNEL_ASK* ask)
    {
        bool ok = false;
        EnterCriticalSection(&gQueueLock);
        if (gQSize < kQueueCap)
        {
            gQueue[gQTail] = *ask;
            gQTail = (gQTail + 1u) % kQueueCap;
            ++gQSize;
            ok = true;
        }
        LeaveCriticalSection(&gQueueLock);
        return ok;
    }

    DWORD WINAPI ReadThreadProc(LPVOID)
    {
        for (;;)
        {
            RS_POP_MESSAGE frame;
            std::memset(&frame, 0, sizeof(frame));
            DWORD bytes = 0;
            if (!ReadFile(gPipe, &frame, sizeof(frame), &bytes, NULL) ||
                bytes != sizeof(frame))
            {
                /* 服务关管/进程退出/短读病态——都是断线 */
                MarkDead();
                return 0;
            }

            InterlockedIncrement(&gFramesSeen);

            switch (frame.msgType)
            {
            case RS_POP_ASK:
                if (!QueuePush(&frame.ask))
                    MarkDead(); /* 队列溢出：病态积压，按断线收口 */
                break;
            case RS_POP_CLIP_MODE:
                /* 常驻开关事实源（issue：接管开→常驻；关→退出常驻） */
                InterlockedExchange(&gClipMode, frame.clipMode ? 1L : 0L);
                break;
            default:
                /* 未知帧类型：前向兼容的取舍——契约只加不改，未来服务
                 * 可能发来本版不认得的帧；忽略它不断线（ASK/CLIP_MODE
                 * 语义不受影响），与「协议病态弃管」的服务侧不对称是
                 * 有意的：弹框是被动方，活着比挑剔有用。 */
                break;
            }
        }
    }
}

bool PopPipe::Start()
{
    gPipe       = NULL;
    gReadThread = NULL;
    gQHead = gQTail = gQSize = 0;
    InterlockedExchange(&gClipMode, 0);

    if (!gQueueLockInit)
    {
        InitializeCriticalSection(&gQueueLock);
        gQueueLockInit = true;
    }
    if (!gWriteLockInit)
    {
        InitializeCriticalSection(&gWriteLock);
        gWriteLockInit = true;
    }

    if (gDeadEvent == NULL)
    {
        gDeadEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (gDeadEvent == NULL)
            return false;
    }
    ResetEvent(gDeadEvent);

    /* 契约名是 ASCII 窄串（RsProto.h 头注成文：L"" 宽字面量在 gcc 用户态
     * 是 32 位 wchar_t，违背固定宽度铁律）——用户态消费侧零扩展 widestring
     * 化，纯 ASCII 无损。 */
    WCHAR wideName[128];
    const char* narrow = RS_POPUP_PIPE_NAME;
    size_t i = 0;
    for (; narrow[i] != '\0' && i + 1 < 128; ++i)
        wideName[i] = (WCHAR)(unsigned char)narrow[i];
    wideName[i] = L'\0';

    gPipe = CreateFileW(wideName, GENERIC_READ | GENERIC_WRITE,
                        0, NULL, OPEN_EXISTING, 0, NULL);
    if (gPipe == INVALID_HANDLE_VALUE)
    {
        gPipe = NULL;
        return false;
    }

    /* 客户端切消息读模式，与服务端 PIPE_READMODE_MESSAGE 对齐——
     * 字节流模式下 ReadFile 可能短读拼帧，定长帧契约靠消息边界保持。 */
    DWORD mode = PIPE_READMODE_MESSAGE;
    if (!SetNamedPipeHandleState(gPipe, &mode, NULL, NULL))
    {
        CloseHandle(gPipe);
        gPipe = NULL;
        return false;
    }

    /* REGISTER 报到：弹框就绪信号，服务在首个 ASK 前等它（SvcPopup.c） */
    RS_POP_MESSAGE reg;
    std::memset(&reg, 0, sizeof(reg));
    reg.msgType = RS_POP_REGISTER;
    if (!WriteFrame(&reg))
    {
        CloseHandle(gPipe);
        gPipe = NULL;
        return false;
    }

    gReadThread = CreateThread(NULL, 0, &ReadThreadProc, NULL, 0, NULL);
    if (gReadThread == NULL)
    {
        CloseHandle(gPipe);
        gPipe = NULL;
        MarkDead();
        return false;
    }
    return true;
}

void PopPipe::Stop()
{
    MarkDead();
    if (gPipe != NULL)
    {
        /* 关管让读取线程的阻塞 ReadFile 失败退出——事件只表势，唤不醒
         * 同步读，必须动句柄本身。 */
        CloseHandle(gPipe);
        gPipe = NULL;
    }
    if (gReadThread != NULL)
    {
        WaitForSingleObject(gReadThread, 2000);
        CloseHandle(gReadThread);
        gReadThread = NULL;
    }
}

bool PopPipe::IsDisconnected()
{
    return IsDead();
}

bool PopPipe::TryPopPending(RS_KERNEL_ASK* out)
{
    if (out == NULL)
        return false;
    bool ok = false;
    EnterCriticalSection(&gQueueLock);
    if (gQSize > 0)
    {
        *out = gQueue[gQHead];
        gQHead = (gQHead + 1u) % kQueueCap;
        --gQSize;
        ok = true;
    }
    LeaveCriticalSection(&gQueueLock);
    return ok;
}

void PopPipe::SendDecision(RS_U64 serial, RS_U32 decision)
{
    RS_POP_MESSAGE frame;
    std::memset(&frame, 0, sizeof(frame));
    frame.msgType  = RS_POP_DECISION;
    frame.decision = decision;
    frame.serial   = serial;
    (void)WriteFrame(&frame); /* 失败已置断开势，收口编排由 PopMain 统一走 */
}

void PopPipe::SendClipEvent(RS_U32 ownerPid, RS_U32 eventKind, RS_U32 reserved,
                            const RS_WCHAR* processImage)
{
    RS_POP_MESSAGE frame;
    std::memset(&frame, 0, sizeof(frame));
    frame.msgType   = RS_POP_CLIP_EVENT;
    frame.ownerPid  = ownerPid;
    frame.eventKind = eventKind;
    frame.reserved  = reserved;
    if (processImage != NULL)
    {
        CopyWide(frame.processImage, RS_PROCESS_MAX, processImage);
    }
    (void)WriteFrame(&frame);
}

void PopPipe::SendCtrlVEvent(RS_U32 vk, RS_U32 targetPid, const RS_WCHAR* targetImage)
{
    RS_POP_MESSAGE frame;
    std::memset(&frame, 0, sizeof(frame));
    frame.msgType       = RS_POP_CLIP_EVENT;
    frame.eventKind     = RS_CLIP_EVENT_KEY;
    frame.reserved      = vk;
    frame.clipTargetPid = targetPid;
    if (targetImage != NULL)
    {
        CopyWide(frame.clipTarget, RS_PROCESS_MAX, targetImage);
    }
    (void)WriteFrame(&frame);
}

void PopPipe::SendChangeEvent(RS_U32 ownerPid, const RS_WCHAR* ownerImage,
                              const RS_WCHAR* textBody)
{
    RS_POP_MESSAGE frame;
    std::memset(&frame, 0, sizeof(frame));
    frame.msgType   = RS_POP_CLIP_EVENT;
    frame.eventKind = RS_CLIP_EVENT_CHANGE;
    frame.ownerPid  = ownerPid;
    if (ownerImage != NULL)
    {
        CopyWide(frame.processImage, RS_PROCESS_MAX, ownerImage);
    }
    if (textBody != NULL)
    {
        frame.clipFlags |= 1u; /* 位 0 = 文本本体随帧携带（RsProto.h 成文） */
        CopyWide(frame.clipText, RS_CLIP_TEXT_MAX + 1u, textBody);
    }
    (void)WriteFrame(&frame);
}

RS_U32 PopPipe::ClipMode()
{
    return (RS_U32)InterlockedCompareExchange(&gClipMode, 0, 0);
}

RS_U32 PopPipe::FramesSeen()
{
    return (RS_U32)InterlockedCompareExchange(&gFramesSeen, 0, 0);
}
