/*
 * SvcClip.c — 剪贴板管控（issue #6）：接管开关、内建剪贴板、遮蔽看护、
 * Ctrl+V 放行窗、写入者访问记录。
 *
 * 平台边界（issue 原文诚实口径，此处成文、日志说明同文）：
 *   Windows 公共 API 枚举不了「谁在读取」剪贴板——v1 只记录全部
 *   **写入者**（popup 的变更监视 + GetClipboardOwner 进程反查）；读取者
 *   因平台无公共观测面不追踪，但接管开启后外部读到的是标记格式而非
 *   真实内容，安全目的已达成。会话 0 限制：钩子/监听住在 popup 常驻
 *   （#9 已落），服务只在会话 0 做剪贴板写入与开关管理。
 *
 * 接管语义（开关开时）：
 *   1. 系统剪贴板只放标记格式 RingSealClip（RegisterClipboardFormat
 *      私有格式）+ 提示文本——外部软件读不到真实内容；
 *   2. 真实数据留在内建剪贴板：环形存最近 N 条；用户会话产生的复制
 *      内容经 popup 变更事件进内建库（popup 报时带数据本体，小数据
 *      走管道；**位图等大对象 v1 只存文本 + 元信息**——超
 *      RS_CLIP_TEXT_MAX 或非文本格式只记写入者，不存数据本体）；
 *   3. 看护定时器（~500ms 一拍）：系统剪贴板当前格式集不含
 *      RingSealClip → EmptyClipboard + 写标记（防外部软件中途换内容
 *      绕过遮蔽）；
 *   4. 用户主动按 Ctrl+V（popup 判定：VK_V + Ctrl + 非 LLMHF_INJECTED
 *      合成键）→ 2 秒放行窗：内建剪贴板真实内容发布回系统剪贴板
 *      （发布时标记格式随内容同挂——popup 回环抑制以标记在场为准，
 *      发布写不弹回声）→ 记日志「user-ctrlv 放行粘贴 → 目标进程」→
 *      窗毕重新遮蔽。放行窗用看护节拍收口（满 2 秒重遮）；**定时
 *      收口失效有看护遮蔽兜底**——看护一拍必查标记在场，状态机
 *      即使病态卡住，下一拍看护也会把系统剪贴板重新遮上（兜底时
 *      放行最长多半拍——v1 半秒级误差可接受，遮蔽不缺失是底线）。
 *
 * 状态机（看护线程单写者——遮蔽/发布/收口全在这一处，无并发竞争）：
 *   关 ──clip on──> 遮蔽（写标记，看护每拍确认在场）
 *   遮蔽 ──Ctrl+V──> 放行窗（发布真实内容，记时点）
 *   放行窗 ──满 2s/再按 Ctrl+V──> 遮蔽（重遮）
 *   遮蔽/放行窗 ──clip off──> 关（EmptyClipboard 清标记，看护停摆）
 *
 * 线程模型：看护线程一条（Sleep 切片节拍）；事件经
 * SvcClipReportEvent 从弹框读取线程递入——只翻原子标志与抄小
 * 缓冲，遮蔽/发布永不发生在弹框读取线程上（剪贴板 Open 竞争重试
 * 可能毫秒级阻塞，不能钉住事件通道）。
 *
 * 会话 0 剪贴板写入面：OpenClipboard(NULL) 绑定调用线程桌面——服务
 * 线程的桌面是会话 0 的 WinSta0\Default。会话 0 与交互会话在 Vista+
 * 共享同一系统剪贴板序列（剪贴板内核态全局，不按会话分隔——隔离的
 * 是桌面堆与输入，不是剪贴板存储）；popup 侧监视见到的变更与服务
 * 写入是同一序列面。真机验证留待真机调试单，此处成文。
 *
 * 持久化：开关状态落 %ProgramData%\RingSeal\config.tsv（行为参数必须
 * 无代码可改——v1 文本配置文件，issue 明定）：单行 "clip\t0|1\n"，变更
 * 即重写；启动加载，缺失按关（默认不接管是保守向）。v1 配置文件只有
 * 这一个键——格式按「键\t值」行设计，后续键同式追加。
 */

#include <stdio.h>
#include <string.h>
#include <wchar.h> /* wcscpy_s/wcscat_s 的文档头是 wchar.h——显式包含，
                     * 不依赖传递链 */

#include "RsSvc.h"

/* 看护节拍（毫秒）：issue 明定 ~500ms */
#define RS_CLIP_WATCH_MS     500u
/* 放行窗长（毫秒）：issue 明定约 2 秒 */
#define RS_CLIP_RELEASE_MS   2000u
/* 内建剪贴板环形容量（条）：文本各留最近一条 */
#define RS_CLIP_RING_CAP     8u
/* 剪贴板访问记录事件环容量（issue #40 容量取舍登记）：64 条。
 * 写入者与 Ctrl+V 两类事件的节奏都是人驱动的拷贝粘贴（秒级到分钟级
 * 一拍）——64 条覆盖最近几十次操作，对「哪些软件在偷摸访问剪贴板」
 * 的查看语义足够；服务事件不进内核环的取舍保持（#5 登记），本环是
 * CLIP_LOG 词条的独立数据源。满覆最老（与内核环同取舍：宁丢老不拦新）。 */
#define RS_CLIP_LOGRING_CAP  64u
/* 遮蔽标记的提示文本（外部软件读到的内容——如实告知剪贴板被接管） */
#define RS_CLIP_MARKER_HINT  "RingSeal clipboard protected"

/* 遮蔽标记格式名：与 popup 侧 PopHook 同一字面量（两侧各自注册，同名
 * 返回同一格式值——Win32 对注册格式名的表是全局的）。 */
#define RS_CLIP_FORMAT_NAME  "RingSealClip"

static HANDLE        gClipThread = NULL;
static volatile LONG gClipExit   = 0;
static volatile LONG gClipModeOn = 0;  /* 接管开关（原子：看护线程与
                                        * UI/CLI 控制面共享） */
static int           gClipInit   = 0;

/* 事件递入面（弹框读取线程 → 看护线程）：原子标志 + 临界区抄小缓冲。
 * 多次事件按「最近一次」合并——变更关心最新复制内容，Ctrl+V 连按
 * 语义本来就是续窗/重遮，丢中间次无害；递入线程零阻塞。 */
static volatile LONG    gEvtChange   = 0;
static volatile LONG    gEvtCtrlV    = 0;
static CRITICAL_SECTION gEvtLock;
static RS_U32           gEvtWriterPid = 0;
static RS_WCHAR         gEvtWriterImage[RS_PROCESS_MAX];
static RS_WCHAR         gEvtText[RS_CLIP_TEXT_MAX + 1u];
static RS_U32           gEvtTargetPid = 0;
static RS_WCHAR         gEvtTargetImage[RS_PROCESS_MAX];

/* 内建剪贴板：环形 N 条文本。并发模型（issue #40 修订）——原「看护
 * 线程独占读写单写者无锁」在有拉取读者（CLIP_VIEW，UI 管道连接线程）
 * 后不再成立：两环（内建库 + 访问记录）统一由 gClipRingLock 保护。
 * 锁内全是定长拷贝（入环一行 ~5KB、拉取至多 8 行），两端持窗都是
 * 微秒级——看护节拍的遮蔽兜底不受押（节拍预算是 500ms 量级，锁
 * 等待比它小五个数量级）。gRingHasData 维持原子面（status 用）。 */
typedef struct RS_CLIP_ENTRY {
    RS_U32   pid;                     /* 写入者 pid（0 不可考） */
    RS_WCHAR writer[RS_PROCESS_MAX];  /* 写入者映像 */
    RS_WCHAR text[RS_CLIP_TEXT_MAX + 1u]; /* 文本本体 */
    RS_U64   timeEpochSec;            /* 入环时刻（Unix epoch 秒——CLIP_VIEW
                                       * 词条的上桌字段，入环即冻结） */
} RS_CLIP_ENTRY;
static RS_CLIP_ENTRY  gRing[RS_CLIP_RING_CAP];
static unsigned       gRingHead  = 0;
static unsigned       gRingCount = 0;
static volatile LONG  gRingHasData = 0; /* status 面共享：内建库非空 */

/* 剪贴板访问记录事件环（issue #40）：CLIP_LOG 词条的数据源——与内核
 * 日志环（SvcLog）分立，不动「svc 事件不进内核环」既有语义（#5 登记
 * 取舍保持）。两类行：
 *   writer — 剪贴板写入者（SvcClip.c 的 change writer 日志同事件）；
 *   ctrlv  — 用户按键 Ctrl+V 的放行粘贴（process/pid 为粘贴目标进程）。
 * 看护线程入环、UI 管道连接线程持锁快照——满覆最老。 */
typedef struct RS_CLIP_EVT {
    RS_U64   timeEpochSec;            /* 事件时刻（Unix epoch 秒） */
    RS_U32   pid;                     /* writer=写入者 pid；ctrlv=目标 pid */
    RS_U32   isCtrlV;                 /* 0=writer 1=ctrlv */
    RS_WCHAR process[RS_PROCESS_MAX]; /* 映像全路径（不可考清零串） */
} RS_CLIP_EVT;
static RS_CLIP_EVT      gEvtRing[RS_CLIP_LOGRING_CAP];
static unsigned         gEvtRingHead  = 0;
static unsigned         gEvtRingCount = 0;
/* 两环统一的互斥锁（内建库 + 访问记录——锁内纯拷贝，见上注） */
static CRITICAL_SECTION gClipRingLock;
static int              gClipRingLockInit = 0;

/* 遮蔽标记格式（运行时注册；0=未注册/注册失败） */
static UINT gMarkerFmt = 0;

/* 放行窗起点时刻（看护线程私有；GetTickCount 域） */
static DWORD gReleaseStartTick = 0;

/* ------------------------------------------------------------------ */
/* 宽串（RS_WCHAR）→ UTF-8 日志转换（与 SvcLog 同款口径：宁截不丢）        */
/* ------------------------------------------------------------------ */
static void
SvcClipWideToUtf8(char *dst, size_t cap, const RS_WCHAR *src)
{
    int need;

    if (cap == 0) {
        return;
    }
    dst[0] = '\0';
    if (src == NULL) {
        return;
    }
    need = WideCharToMultiByte(CP_UTF8, 0, (LPCWCH)src, -1, dst, (int)cap,
                               NULL, NULL);
    if (need <= 0) {
        size_t i;

        for (i = 0; src[i] != 0 && i + 1 < cap; i++) {
            dst[i] = src[i] < 0x80 ? (char)src[i] : '?';
        }
        dst[i] = '\0';
    }
}

/* 定长宽域抄录（帧/事件面通用）：截断保 NUL */
static void
SvcClipCopyWide(RS_WCHAR *dst, size_t capChars, const RS_WCHAR *src)
{
    size_t n = 0;

    if (capChars == 0) {
        return;
    }
    if (src != NULL) {
        for (; n + 1 < capChars && src[n] != 0; n++) {
            dst[n] = src[n];
        }
    }
    dst[n] = 0;
}

/* ------------------------------------------------------------------ */
/* 剪贴板写入原语（全部看护线程内调用）。                                   */
/* OpenClipboard 竞争重试：剪贴板是全局序列化对象，他进程持有时 Open 失败    */
/* ——短重试窗内避让（照护看节拍预算，重试总长 << 500ms）。                  */
/* ------------------------------------------------------------------ */
static int
SvcClipOpenBoard(void)
{
    int tries;

    for (tries = 0; tries < 10; tries++) {
        if (OpenClipboard(NULL)) {
            return 1;
        }
        Sleep(20);
    }
    return 0;
}

/* 遮蔽写：EmptyClipboard + 标记格式（占位数据）+ 提示文本。
 * 外部软件枚举到的就是这个格式集——真实内容不在场。失败返回 0。 */
static int
SvcClipWriteMask(void)
{
    static const char markerBody[] = "RS1";
    HGLOBAL hMarker = NULL;
    HGLOBAL hText   = NULL;
    char   *dst;
    size_t  hintLen = sizeof(RS_CLIP_MARKER_HINT); /* 含 NUL */
    int     ok = 0;

    if (gMarkerFmt == 0 || !SvcClipOpenBoard()) {
        return 0;
    }

    hMarker = GlobalAlloc(GMEM_MOVEABLE, sizeof(markerBody));
    hText   = GlobalAlloc(GMEM_MOVEABLE, hintLen);
    if (hMarker == NULL || hText == NULL) {
        goto fail;
    }

    dst = (char *)GlobalLock(hMarker);
    if (dst == NULL) {
        goto fail;
    }
    memcpy(dst, markerBody, sizeof(markerBody));
    GlobalUnlock(hMarker);

    dst = (char *)GlobalLock(hText);
    if (dst == NULL) {
        goto fail;
    }
    memcpy(dst, RS_CLIP_MARKER_HINT, hintLen);
    GlobalUnlock(hText);

    if (!EmptyClipboard()) {
        goto fail;
    }

    /* SetClipboardData 成功后内存所有权移交系统——失败才由本方释放。
     * 标记与文本任一不上都算遮蔽失败（格式集整体才是遮蔽的意义）。 */
    if (SetClipboardData(gMarkerFmt, hMarker) == NULL) {
        goto fail;
    }
    hMarker = NULL; /* 所有权已移交 */
    if (SetClipboardData(CF_TEXT, hText) == NULL) {
        goto fail;
    }
    hText = NULL;
    ok = 1;

fail:
    if (hMarker != NULL) {
        GlobalFree(hMarker);
    }
    if (hText != NULL) {
        GlobalFree(hText);
    }
    CloseClipboard();
    return ok;
}

/* 真实内容发布（放行窗起点）：EmptyClipboard + 标记格式（同挂——popup
 * 回环抑制以标记在场为准，发布写不弹回声）+ 内建库最新文本
 * （CF_UNICODETEXT）。内建库空/无文本按失败返回——放行窗不开。 */
static int
SvcClipWriteRelease(void)
{
    static const char markerBody[] = "RS1";
    HGLOBAL hMarker = NULL;
    HGLOBAL hText   = NULL;
    char   *dst;
    WCHAR  *wdst;
    const RS_WCHAR *latest = NULL;
    size_t  wlen = 0;
    int     ok = 0;

    if (gRingCount > 0) {
        unsigned idx = (gRingHead + gRingCount - 1) % RS_CLIP_RING_CAP;

        if (gRing[idx].text[0] != 0) {
            latest = gRing[idx].text;
            while (latest[wlen] != 0) {
                wlen++;
            }
        }
    }
    if (latest == NULL || wlen == 0 || gMarkerFmt == 0 ||
        !SvcClipOpenBoard()) {
        return 0;
    }

    hMarker = GlobalAlloc(GMEM_MOVEABLE, sizeof(markerBody));
    hText   = GlobalAlloc(GMEM_MOVEABLE, (wlen + 1) * sizeof(WCHAR));
    if (hMarker == NULL || hText == NULL) {
        goto fail;
    }

    dst = (char *)GlobalLock(hMarker);
    if (dst == NULL) {
        goto fail;
    }
    memcpy(dst, markerBody, sizeof(markerBody));
    GlobalUnlock(hMarker);

    wdst = (WCHAR *)GlobalLock(hText);
    if (wdst == NULL) {
        goto fail;
    }
    /* RS_WCHAR 与 WCHAR 同宽（SvcMain.c 静态断言）——逐码点直拷含 NUL */
    {
        size_t i;

        for (i = 0; i <= wlen; i++) {
            wdst[i] = (WCHAR)latest[i];
        }
    }
    GlobalUnlock(hText);

    if (!EmptyClipboard()) {
        goto fail;
    }

    if (SetClipboardData(gMarkerFmt, hMarker) == NULL) {
        goto fail;
    }
    hMarker = NULL;
    if (SetClipboardData(CF_UNICODETEXT, hText) == NULL) {
        goto fail;
    }
    hText = NULL;
    ok = 1;

fail:
    if (hMarker != NULL) {
        GlobalFree(hMarker);
    }
    if (hText != NULL) {
        GlobalFree(hText);
    }
    CloseClipboard();
    return ok;
}

/* 清标记（接管关/服务退出时）：系统剪贴板里只剩我方遮蔽内容——
 * EmptyClipboard 整体清掉还剪贴板白纸（接管期间外部内容本就进不来，
 * 清空无损失；服务散了更不能留一团标记挡用户正常复制粘贴）。 */
static void
SvcClipClearMask(void)
{
    if (SvcClipOpenBoard()) {
        (void)EmptyClipboard();
        CloseClipboard();
    }
}

/* 剪贴板当前格式集是否含标记（看护判据） */
static int
SvcClipMarkerPresent(void)
{
    return gMarkerFmt != 0 && IsClipboardFormatAvailable(gMarkerFmt);
}

/* ------------------------------------------------------------------ */
/* 内建库入环（看护线程单写者）                                             */
/* ------------------------------------------------------------------ */
static void
SvcClipRingPush(RS_U32 pid, const RS_WCHAR *writer, const RS_WCHAR *text)
{
    RS_CLIP_ENTRY *e;
    unsigned       idx;
    FILETIME       ft;
    ULONGLONG      ft100ns;

    /* 入环时刻墙钟化（Unix epoch 秒）：FileTime UTC 100ns 减 1601→1970
     * 偏移（11644473600 秒）再除 10^7——与 SvcLogInterruptToEpochSec
     * 同一张墙钟面，CLIP_VIEW/CLIP_LOG 两端与 LOG 词条同口径上桌。
     * 采样在锁外（时钟读取无副作用），拷贝写环在锁内。 */
    RS_U64 epochSec = 0;

    GetSystemTimeAsFileTime(&ft);
    ft100ns = ((ULONGLONG)ft.dwHighDateTime << 32) | (ULONGLONG)ft.dwLowDateTime;
    if (ft100ns >= (ULONGLONG)11644473600ull * 10000000ull) {
        epochSec = (RS_U64)((ft100ns - (ULONGLONG)11644473600ull * 10000000ull)
                            / 10000000ull);
    }

    if (!gClipRingLockInit) {
        return; /* 防御：Start 未跑/已 Stop 时不入环（正常路径到不了） */
    }
    EnterCriticalSection(&gClipRingLock);
    if (gRingCount < RS_CLIP_RING_CAP) {
        idx = (gRingHead + gRingCount) % RS_CLIP_RING_CAP;
        gRingCount++;
    } else {
        idx = gRingHead;
        gRingHead = (gRingHead + 1) % RS_CLIP_RING_CAP;
    }
    e = &gRing[idx];
    e->pid = pid;
    SvcClipCopyWide(e->writer, RS_PROCESS_MAX, writer);
    SvcClipCopyWide(e->text, RS_CLIP_TEXT_MAX + 1u, text);
    e->timeEpochSec = epochSec;
    LeaveCriticalSection(&gClipRingLock);
    InterlockedExchange(&gRingHasData, 1);
}

/* 访问记录事件入环（看护线程入环、拉取侧持锁快照——两环同一把
 * gClipRingLock，锁内纯拷贝微秒级，无格式化/分配）。 */
static void
SvcClipEvtRingPush(RS_U32 pid, const RS_WCHAR *process, int isCtrlV)
{
    RS_CLIP_EVT *e;
    unsigned     idx;
    FILETIME     ft;
    ULONGLONG    ft100ns;
    RS_U64       epochSec = 0;

    GetSystemTimeAsFileTime(&ft);
    ft100ns = ((ULONGLONG)ft.dwHighDateTime << 32) | (ULONGLONG)ft.dwLowDateTime;
    if (ft100ns >= (ULONGLONG)11644473600ull * 10000000ull) {
        epochSec = (RS_U64)((ft100ns - (ULONGLONG)11644473600ull * 10000000ull)
                            / 10000000ull);
    }

    if (!gClipRingLockInit) {
        return; /* 防御：Start 未跑/已 Stop 时不入环（正常路径到不了） */
    }
    EnterCriticalSection(&gClipRingLock);
    if (gEvtRingCount < RS_CLIP_LOGRING_CAP) {
        idx = (gEvtRingHead + gEvtRingCount) % RS_CLIP_LOGRING_CAP;
        gEvtRingCount++;
    } else {
        idx = gEvtRingHead;
        gEvtRingHead = (gEvtRingHead + 1) % RS_CLIP_LOGRING_CAP;
    }
    e = &gEvtRing[idx];
    e->pid          = pid;
    e->isCtrlV      = isCtrlV ? 1u : 0u;
    e->timeEpochSec = epochSec;
    SvcClipCopyWide(e->process, RS_PROCESS_MAX, process);
    LeaveCriticalSection(&gClipRingLock);
}

/* ------------------------------------------------------------------ */
/* 事件消费（看护线程拍面）：把弹框递入面抄进本轮私有副本。                  */
/* ------------------------------------------------------------------ */
static void
SvcClipTakeEvents(int *hasChange, int *hasCtrlV,
                  RS_U32 *writerPid, RS_WCHAR *writerImage,
                  RS_WCHAR *text,
                  RS_U32 *targetPid, RS_WCHAR *targetImage)
{
    *hasChange = (int)InterlockedExchange(&gEvtChange, 0);
    *hasCtrlV  = (int)InterlockedExchange(&gEvtCtrlV, 0);

    EnterCriticalSection(&gEvtLock);
    *writerPid = gEvtWriterPid;
    *targetPid = gEvtTargetPid;
    SvcClipCopyWide(writerImage, RS_PROCESS_MAX, gEvtWriterImage);
    SvcClipCopyWide(targetImage, RS_PROCESS_MAX, gEvtTargetImage);
    SvcClipCopyWide(text, RS_CLIP_TEXT_MAX + 1u, gEvtText);
    gEvtText[0] = 0; /* 已消费清空——大缓冲不留残（防无新事件时复读） */
    LeaveCriticalSection(&gEvtLock);
}

/* 放行窗提前收口（再按 Ctrl+V）/满时收口共用：重遮 + 落 state。 */
static void
SvcClipRemaskToState1(int *state, const char *what)
{
    if (!SvcClipWriteMask()) {
        SvcLogEvent("svc clip re-mask write failed (%s)", what);
    }
    *state = 1;
}

/* ------------------------------------------------------------------ */
/* 看护线程主函数：节拍循环——开关边沿 → 事件消费 → 状态机推进 → 看护          */
/* 判遮蔽。节拍用 Sleep 切片（看护语义不要求精确时钟，切片让停止灵敏）。    */
/* ------------------------------------------------------------------ */
static DWORD WINAPI
SvcClipWatchMain(LPVOID param)
{
    int state = 0; /* 0=关 1=遮蔽 2=放行窗 */
    int wasOn = 0;

    (void)param;

    while (!gClipExit && WaitForSingleObject(gStopEvent, 0) == WAIT_TIMEOUT) {
        int      hasChange;
        int      hasCtrlV;
        RS_U32   writerPid;
        RS_U32   targetPid;
        RS_WCHAR writerImage[RS_PROCESS_MAX];
        RS_WCHAR targetImage[RS_PROCESS_MAX];
        RS_WCHAR text[RS_CLIP_TEXT_MAX + 1u];
        int      on = (int)InterlockedCompareExchange(&gClipModeOn, 0, 0);

        /* ---- 开关边沿：on 升起 → 进遮蔽；落下 → 清标记停摆 ---- */
        if (on && !wasOn) {
            state = 1;
            if (!SvcClipWriteMask()) {
                SvcLogEvent("svc clip mask write failed (takeover on)");
            }
        } else if (!on && wasOn) {
            SvcClipClearMask();
            state = 0;
        }
        wasOn = on;

        /* ---- 事件消费（弹框递入面 → 本轮副本）---- */
        SvcClipTakeEvents(&hasChange, &hasCtrlV,
                          &writerPid, writerImage, text,
                          &targetPid, targetImage);

        if (hasChange) {
            /* 变更事件：写入者日志 + 数据本体进内建库。
             * 平台边界（成文）：读访问无公共观测面——本行记的是写入
             * 者；「哪些软件在偷摸访问我的剪贴板」的 v1 口径就是写入面。 */
            char writerUtf8[RS_PROCESS_MAX * 2];

            SvcClipWideToUtf8(writerUtf8, sizeof(writerUtf8), writerImage);
            SvcLogEvent("svc clip change writer=pid:%lu %s%s",
                        (unsigned long)writerPid,
                        writerUtf8[0] != '\0' ? writerUtf8 : "(unknown)",
                        text[0] != 0 ? "" : " (no text body)");
            /* 访问记录事件环（issue #40，CLIP_LOG 的 writer 类行）——
             * 与文件日志同事件双落：文件是持久面，环是 UI 查看面 */
            SvcClipEvtRingPush(writerPid, writerImage, 0);
            if (text[0] != 0) {
                SvcClipRingPush(writerPid, writerImage, text);
            }
        }

        if (hasCtrlV) {
            char targetUtf8[RS_PROCESS_MAX * 2];

            SvcClipWideToUtf8(targetUtf8, sizeof(targetUtf8), targetImage);
            /* 访问记录事件环（issue #40，CLIP_LOG 的 ctrlv 类行）——
             * 用户按键事实本身即记录对象（#8 原句「用户按键了」），
             * 不随遮蔽态/放行成败分喇叭：按键即记一笔 */
            SvcClipEvtRingPush(targetPid, targetImage, 1);
            if (on && state == 1) {
                /* 遮蔽态 + 接管开 → 开放行窗（issue 核心路径） */
                if (SvcClipWriteRelease()) {
                    state = 2;
                    gReleaseStartTick = GetTickCount();
                    SvcLogEvent("svc clip user-ctrlv release-paste -> target pid:%lu %s",
                                (unsigned long)targetPid,
                                targetUtf8[0] != '\0' ? targetUtf8 : "(unknown)");
                } else {
                    /* 无可发布（内建库空）或写失败（剪贴板竞争/会话
                     * 面限制——会话 0 写入面见头注成文）——窗不开，
                     * 系统剪贴板保持遮蔽（用户本次粘贴得到提示文本；
                     * 日志如实记不写，看护节拍继续兜遮蔽） */
                    SvcLogEvent("svc clip user-ctrlv no content to release -> target pid:%lu %s",
                                (unsigned long)targetPid,
                                targetUtf8[0] != '\0' ? targetUtf8 : "(unknown)");
                }
            } else if (on && state == 2) {
                /* 放行窗内再按：提前收口重遮（再按 = 本次粘贴已落，
                 * 窗不必再留） */
                SvcClipRemaskToState1(&state, "ctrlv re-press");
                SvcLogEvent("svc clip user-ctrlv release-window closed early -> target pid:%lu %s",
                            (unsigned long)targetPid,
                            targetUtf8[0] != '\0' ? targetUtf8 : "(unknown)");
            } else {
                /* 接管关时的 Ctrl+V：不干预（系统剪贴板本就自由）——
                 * 记一笔证明按键面在岗 */
                SvcLogEvent("svc clip user-ctrlv ignored (takeover off) target pid:%lu %s",
                            (unsigned long)targetPid,
                            targetUtf8[0] != '\0' ? targetUtf8 : "(unknown)");
            }
        }

        /* ---- 状态机推进 + 看护判遮蔽 ---- */
        if (on && state == 2) {
            /* 放行窗定时收口：满 2 秒重遮 */
            if ((DWORD)(GetTickCount() - gReleaseStartTick) >= RS_CLIP_RELEASE_MS) {
                SvcClipRemaskToState1(&state, "window close");
                SvcLogEvent("svc clip release window closed (2s)");
            }
        }
        if (on && state == 1) {
            /* 看护（issue 明定）：格式集不含标记 → 重遮蔽。
             * 防外部软件中途换内容绕过遮蔽；**也是放行窗定时收口失效
             * 的兜底遮蔽**——state 病态卡住时标记同样不在场，下一拍
             * 必被本段遮回：遮蔽不缺失是底线。
             * 写不进（他进程持剪贴板）下拍再试——看护语义本身就是节拍
             * 重试，失败不记日志（试写是常态动作，OpenClipboard 的
             * 竞争重试窗已吸收短争抢；久持的极端面看护节拍继续压）。 */
            if (!SvcClipMarkerPresent()) {
                (void)SvcClipWriteMask();
            }
        }

        /* 节拍：切片等退出（停止灵敏；看护语义不要求精确时钟） */
        {
            unsigned slept = 0;

            while (slept < RS_CLIP_WATCH_MS && !gClipExit &&
                   WaitForSingleObject(gStopEvent, 0) == WAIT_TIMEOUT) {
                Sleep(50);
                slept += 50;
            }
        }
    }

    /* 退出路径：接管开着则清标记（服务散了不能留一团标记挡用户正常
     * 复制粘贴——常驻线程必须有明确退出路径 + 每条资源有清理） */
    if (InterlockedCompareExchange(&gClipModeOn, 0, 0) != 0) {
        SvcClipClearMask();
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 持久化：config.tsv（键\t值 行；v1 只有 clip 一键）                       */
/* ------------------------------------------------------------------ */
static void
SvcClipConfigPath(WCHAR *out, size_t capChars)
{
    (void)wcscpy_s(out, capChars, gDataDir);
    (void)wcscat_s(out, capChars, L"\\config.tsv");
}

static int
SvcClipLoadConfig(void)
{
    WCHAR path[MAX_PATH];
    FILE *fp;
    char  line[256];
    int   on = 0;

    SvcClipConfigPath(path, MAX_PATH);
    fp = _wfopen(path, L"rb");
    if (fp == NULL) {
        return 0; /* 首装无文件：默认关（保守向） */
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (line[0] == 'c' && strncmp(line, "clip\t", 5) == 0) {
            on = (line[5] == '1') ? 1 : 0;
        }
    }
    fclose(fp);
    return on;
}

static int
SvcClipSaveConfig(int on)
{
    WCHAR path[MAX_PATH];
    FILE *fp;
    int   ok = 0;

    SvcClipConfigPath(path, MAX_PATH);
    fp = _wfopen(path, L"wb");
    if (fp != NULL) {
        const char *line = on ? "clip\t1\n" : "clip\t0\n";

        if (fwrite(line, 1, strlen(line), fp) == strlen(line)) {
            ok = 1;
        }
        fclose(fp);
    }
    return ok;
}

/* ------------------------------------------------------------------ */
/* 对外界面                                                              */
/* ------------------------------------------------------------------ */
int
SvcClipStart(void)
{
    gClipExit = 0;
    gRingHead = 0;
    gRingCount = 0;
    gEvtRingHead = 0;
    gEvtRingCount = 0;
    InterlockedExchange(&gRingHasData, 0);
    InterlockedExchange(&gEvtChange, 0);
    InterlockedExchange(&gEvtCtrlV, 0);
    InitializeCriticalSection(&gEvtLock);
    InitializeCriticalSection(&gClipRingLock);
    gClipRingLockInit = 1;

    /* 注册私有格式（同名返回同值——popup 侧 PopHook 注册的同名格式
     * 与本侧同值，回环抑制判据成立的前提） */
    gMarkerFmt = RegisterClipboardFormatA(RS_CLIP_FORMAT_NAME);
    if (gMarkerFmt == 0) {
        SvcLogEvent("svc clip RegisterClipboardFormat failed err=%lu",
                    GetLastError());
        /* 不致命：接管面整体不可用（写遮蔽必败），看护线程照起——
         * 开关语义与日志面一致，遮蔽缺失在日志里如实可见 */
    }

    /* 启动加载开关（config.tsv——行为参数无代码可改的落点） */
    InterlockedExchange(&gClipModeOn, SvcClipLoadConfig());
    gClipInit = 1;

    gClipThread = CreateThread(NULL, 0, SvcClipWatchMain, NULL, 0, NULL);
    if (gClipThread == NULL) {
        gClipInit = 0;
        gClipRingLockInit = 0;
        DeleteCriticalSection(&gEvtLock);
        DeleteCriticalSection(&gClipRingLock);
        return 0;
    }

    SvcLogEvent("svc clip module started takeover=%u (platform note: "
                "readers not enumerable via public API - writers only)",
                (unsigned int)InterlockedCompareExchange(&gClipModeOn, 0, 0));
    return 1;
}

void
SvcClipStop(void)
{
    if (!gClipInit) {
        return;
    }
    InterlockedExchange(&gClipExit, 1);
    if (gClipThread != NULL) {
        WaitForSingleObject(gClipThread, 5000);
        CloseHandle(gClipThread);
        gClipThread = NULL;
    }
    gClipInit = 0;
    gClipRingLockInit = 0;
    DeleteCriticalSection(&gEvtLock);
    DeleteCriticalSection(&gClipRingLock);
    SvcLogEvent("svc clip module stopped");
}

int
SvcClipSetMode(int on)
{
    long prev = InterlockedExchange(&gClipModeOn, on ? 1 : 0);

    if (!SvcClipSaveConfig(on)) {
        SvcLogEvent("svc clip config save failed (mode %s)", on ? "on" : "off");
    }
    /* 开关状态变更写日志（issue 明定）；遮蔽/清标记动作由看护线程
     * 下一拍边沿完成——控制面零阻塞。 */
    SvcLogEvent("svc clip takeover %s (was %s)",
                on ? "on" : "off",
                prev ? "on" : "off");
    return 1;
}

int
SvcClipStatus(void)
{
    return (int)InterlockedCompareExchange(&gClipModeOn, 0, 0);
}

void
SvcClipReportEvent(const RS_POP_MESSAGE *frame)
{
    if (frame == NULL) {
        return;
    }

    if (frame->eventKind == RS_CLIP_EVENT_CHANGE) {
        EnterCriticalSection(&gEvtLock);
        gEvtWriterPid = frame->ownerPid;
        SvcClipCopyWide(gEvtWriterImage, RS_PROCESS_MAX, frame->processImage);
        if ((frame->clipFlags & 1u) != 0) {
            SvcClipCopyWide(gEvtText, RS_CLIP_TEXT_MAX + 1u, frame->clipText);
        } else {
            gEvtText[0] = 0; /* 无文本本体（超限/非文本）：元信息口径 */
        }
        LeaveCriticalSection(&gEvtLock);
        InterlockedExchange(&gEvtChange, 1);
    } else if (frame->eventKind == RS_CLIP_EVENT_KEY) {
        EnterCriticalSection(&gEvtLock);
        gEvtTargetPid = frame->clipTargetPid;
        SvcClipCopyWide(gEvtTargetImage, RS_PROCESS_MAX, frame->clipTarget);
        LeaveCriticalSection(&gEvtLock);
        InterlockedExchange(&gEvtCtrlV, 1);
    }
    /* 其余 eventKind：契约外/未来值——忽略（前向兼容方向，与弹框侧
     * 未知帧忽略同取舍） */
}

/* ------------------------------------------------------------------ */
/* UI 管道拉取面（issue #40，CLIP_LOG / CLIP_VIEW 词条服务端的数据端）      */
/* ------------------------------------------------------------------ */

/* 访问记录快照：最近 maxCount 条按时间升序抄进 out（time/type/pid/
 * process 均已冻结为快照字段——环存续期间条目不再变动，满覆淘汰的
 * 老条目自然缺席）。调用方是 UI 管道连接线程；入环写者是看护线程，
 * 拷贝窗持 gClipRingLock 互斥（锁内纯拷贝，微秒级）。返回条数。 */
RS_U32
SvcClipLogPull(RS_CLIP_LOG_ROW *out, RS_U32 maxCount)
{
    RS_U32 i;
    RS_U32 n = 0;

    if (out == NULL || maxCount == 0 || !gClipRingLockInit) {
        return 0;
    }

    EnterCriticalSection(&gClipRingLock);
    for (i = 0; i < gEvtRingCount && n < maxCount; i++) {
        unsigned idx = (gEvtRingHead + i) % RS_CLIP_LOGRING_CAP;

        out[n].timeEpochSec = gEvtRing[idx].timeEpochSec;
        out[n].pid          = gEvtRing[idx].pid;
        out[n].isCtrlV      = gEvtRing[idx].isCtrlV;
        SvcClipCopyWide(out[n].process, RS_PROCESS_MAX, gEvtRing[idx].process);
        n++;
    }
    LeaveCriticalSection(&gClipRingLock);
    return n;
}

/* 内建剪贴板槽位快照：环内现存条目按序位（0 最老）抄进 out。
 * 与入环写者（看护线程）同一把 gClipRingLock 互斥——拷贝窗微秒级，
 * 看护节拍的遮蔽兜底不受押（锁内无等待型操作，节拍预算比锁持窗
 * 大五个数量级）。文本本体不上桌（契约：内容不出服务进程边界）。 */
RS_U32
SvcClipViewPull(RS_CLIP_VIEW_ROW *out, RS_U32 maxCount)
{
    RS_U32 i;
    RS_U32 n = 0;

    if (out == NULL || maxCount == 0 || !gClipRingLockInit) {
        return 0;
    }

    EnterCriticalSection(&gClipRingLock);
    for (i = 0; i < gRingCount && n < maxCount; i++) {
        unsigned idx = (gRingHead + i) % RS_CLIP_RING_CAP;

        out[n].idx          = i;
        out[n].timeEpochSec = gRing[idx].timeEpochSec;
        out[n].pid          = gRing[idx].pid;
        SvcClipCopyWide(out[n].writer, RS_PROCESS_MAX, gRing[idx].writer);
        n++;
    }
    LeaveCriticalSection(&gClipRingLock);
    return n;
}
