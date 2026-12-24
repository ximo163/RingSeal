/*
 * KLog.c — 日志环形缓冲（1024 条 RS_KERNEL_LOG，非分页）+ KSPIN_LOCK。
 *
 * serial 单调 +1，即拉取游标。环满时新条目覆盖最老条目（head 前移）——
 * 日志面取舍：宁丢老日志不拦新访问，拦截路径永不为日志阻塞。
 *
 * 批拉取语义（issue #2 成文）：
 *   - 批 ≤ RS_LOG_BATCH_MAX（16）条，按 serial 升序装进 batch；
 *   - 本批为空（环内暂无更多条目）时 nextCursor = 0（服务侧轮询
 *     节奏自控）；给出条目时 nextCursor = 本批末条 serial——游标
 *     是持久位点，服务以它续拉，即使已拉到环内最新也不回退
 *     （回退则游标锁死、后续条目永不可达）；
 *   - 游标落后于最老条目时从最老条目续给——不丢批也不重批：
 *     cursor < oldestSerial 视同 cursor = oldestSerial - 1，
 *     本批从最老条目开始（已被覆盖的中间条目不可恢复，取舍成文）。
 *
 * serial 从 1 起编（0 留给「游标无效/从头开始」的语义位）。
 */

#include "RingSeal.h"

#define KLOG_CAPACITY 1024u

static RS_KERNEL_LOG gLogRing[KLOG_CAPACITY];
static KSPIN_LOCK    gLogLock;
static ULONG         gLogHead;    /* 最老条目的槽位下标 */
static ULONG         gLogCount;   /* 环内有效条目数 */
static RS_U64        gLogNextSerial = 1;

void
KLogInit (
    void
    )
{
    KeInitializeSpinLock(&gLogLock);
    RtlZeroMemory(gLogRing, sizeof(gLogRing));
    gLogHead  = 0;
    gLogCount = 0;
    gLogNextSerial = 1;
}

void
KLogUninit (
    void
    )
{
    /* 环形缓冲是静态存储，无堆内存可释——清零复位语义即可 */
    KIRQL irql;

    KeAcquireSpinLock(&gLogLock, &irql);
    gLogHead  = 0;
    gLogCount = 0;
    KeReleaseSpinLock(&gLogLock, irql);
}

/* 宽串拷入定长缓冲并强制 NUL 终止；超长截断（日志面宁截不丢，
 * 见 RingSeal.h 头注） */
static void
KLogCopyStr (
    _Out_writes_(capChars) PWSTR dst,
    _In_ ULONG capChars,
    _In_opt_ PCWSTR src
    )
{
    ULONG i = 0;

    if (capChars == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = L'\0';
        return;
    }
    while (src[i] != L'\0' && i + 1 < capChars) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = L'\0';
}

void
KLogAdd (
    _In_ RS_U32 processId,
    _In_ RS_U32 kind,
    _In_ RS_U32 op,
    _In_ RS_U32 action,
    _In_ PCWSTR process,
    _In_ PCWSTR target
    )
{
    KIRQL         irql;
    ULONG         slot;
    RS_KERNEL_LOG *entry;

    KeAcquireSpinLock(&gLogLock, &irql);

    if (gLogCount < KLOG_CAPACITY) {
        slot = (gLogHead + gLogCount) % KLOG_CAPACITY;
        gLogCount++;
    } else {
        /* 环满：覆盖最老槽位，head 前移一格 */
        slot = gLogHead;
        gLogHead = (gLogHead + 1) % KLOG_CAPACITY;
    }

    entry = &gLogRing[slot];
    entry->serial    = gLogNextSerial++;
    entry->time      = KeQueryInterruptTime();
    entry->processId = processId;
    entry->kind      = kind;
    entry->op        = op;
    entry->action    = action;
    entry->reserved  = 0;
    KLogCopyStr(entry->process, RS_PROCESS_MAX, process);
    KLogCopyStr(entry->target,  RS_TARGET_MAX,  target);

    KeReleaseSpinLock(&gLogLock, irql);
}

void
KLogPull (
    _In_ RS_U64 cursor,
    _Out_ RS_LOG_BATCH *batch
    )
{
    KIRQL  irql;
    RS_U64 oldestSerial;
    RS_U64 newestSerial;
    RS_U64 firstWanted;
    ULONG  startIdx;
    ULONG  avail;
    ULONG  n;
    ULONG  i;

    if (batch == NULL) {
        return;
    }
    RtlZeroMemory(batch, sizeof(RS_LOG_BATCH));

    KeAcquireSpinLock(&gLogLock, &irql);

    if (gLogCount == 0) {
        KeReleaseSpinLock(&gLogLock, irql);
        batch->count      = 0;
        batch->nextCursor = 0;
        return;
    }

    /* 最老条目在 head 槽，最新条目在 (head + count - 1) 槽；
     * serial 与槽位序一致（分配顺序即环内顺序） */
    oldestSerial = gLogRing[gLogHead].serial;
    newestSerial = gLogRing[(gLogHead + gLogCount - 1) % KLOG_CAPACITY].serial;

    /* cursor 语义：调用方已收到 serial ≤ cursor 的全部条目，
     * 本批从 cursor + 1 开始给。游标落后（cursor + 1 < oldestSerial，
     * 含 cursor = 0 的从头拉取）时从最老条目续给。 */
    firstWanted = cursor + 1;
    if (firstWanted < oldestSerial || cursor == 0) {
        firstWanted = oldestSerial;
    }

    if (firstWanted > newestSerial) {
        /* 游标已齐头或超前：暂无更多 */
        KeReleaseSpinLock(&gLogLock, irql);
        batch->count      = 0;
        batch->nextCursor = 0;
        return;
    }

    /* firstWanted 与 oldestSerial 的差即环内偏移（serial 连续分配，
     * 覆盖只发生在最老端——被覆盖段 serial 不连续但在 oldest 之下，
     * 对 oldest 起计的偏移无影响） */
    startIdx = (ULONG)(firstWanted - oldestSerial);
    avail    = gLogCount - startIdx;
    n        = avail < RS_LOG_BATCH_MAX ? avail : RS_LOG_BATCH_MAX;

    for (i = 0; i < n; i++) {
        ULONG srcSlot = (gLogHead + startIdx + i) % KLOG_CAPACITY;

        RtlCopyMemory(&batch->entries[i], &gLogRing[srcSlot], sizeof(RS_KERNEL_LOG));
    }
    batch->count = n;

    /* 游标推进语义：只要本批给出了条目，nextCursor 就推进到本批末条
     * 的 serial——游标是持久位点，服务以它续拉。若拉到环内最新却把
     * nextCursor 置 0，服务的 cursor 将永久停在最后一批末尾：后续
     * 新条目 serial 更大，firstWanted=cursor+1 恒小于它们但永不推进，
     * 拉取面自此锁死。故 nextCursor=0 仅用于「本批空」（暂无更多）
     * 一路，给出条目时游标必须随批前进。 */
    batch->nextCursor = batch->entries[n - 1].serial;

    KeReleaseSpinLock(&gLogLock, irql);
}
