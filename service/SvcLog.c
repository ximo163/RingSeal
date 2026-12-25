/*
 * SvcLog.c — 内核日志拉取落盘 + 服务自身事件 + 内存环（issue #5）。
 *
 * 拉取线程：周期 ~1s 经 SvcDriverSend(RS_MSG_LOG_PULL) 拉批（请求体
 * msgType + 游标 RS_U64，与内核 KComm.c 的布局校验逐字对齐），内核回
 * RS_LOG_BATCH（≤ RS_LOG_BATCH_MAX 条）。nextCursor=0 表示本批为空
 * （环内暂无更多）——游标不动，下周期再拉；给出条目时游标推进到本批
 * 末条 serial（KLog.c 头注语义）。
 *
 * 落盘：%ProgramData%\RingSeal\logs\<YYYY-MM-DD>.log，经 common/RsLog
 * 追加写（RsLog 自带 [时间戳] 前缀与即时 flush）；跨零点按日换文件
 * 重开（日期串变了即关旧开新）。内核条目一行一条：
 *   k<TAB>serial<TAB>kind<TAB>op<TAB>action<TAB>pid<TAB>进程<TAB>目标
 * 进程/目标从 RS_WCHAR 转 UTF-8——ASCII 域直拷，非 ASCII 按 UTF-16 →
 * UTF-8 手工编码（不引 WideCharToMultiByte 之外的依赖——Win32 自带，
 * 用之）。
 *
 * 服务自身事件：SvcLogEvent 写同一日志文件，行前缀「svc」（kind 位
 * 以文本前缀区分两类行——issue 原文语义）。事件不进内存环。
 *
 * 内存环：内核条目原样入环（RS_KERNEL_LOG 二进制语义，UI 管道
 * LOG_PULL 的数据源），容量 RS_SVC_LOGRING_CAP 满覆最老——与内核
 * 环同取舍（宁丢老日志不拦新访问）。环 serial 即内核 serial，游标
 * 语义与内核一致（serial > cursor 的条目升序给）。
 *
 * 「日志与协议间不要互相转换两次」：拉到的 RS_KERNEL_LOG 直接格式化
 * （文件行）+ 直接入环（二进制）——无中间表示层。
 */

#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <wchar.h> /* wcscpy_s/wcscat_s 的文档头是 wchar.h——显式包含，
                     * 不依赖传递链 */

#include "RsSvc.h"

#define RS_LOG_PULL_INTERVAL_MS 1000u

static HANDLE           gLogThread = NULL;
static volatile LONG    gLogExit   = 0;
static CRITICAL_SECTION gLogLock;
static int              gLogInit   = 0;

/* 当日日志文件状态（临界区保护：拉取线程写内核条目、任意线程写事件） */
static RS_LOG gFileLog;
static char   gFileDate[16] = ""; /* 当前打开文件对应的 YYYY-MM-DD */

/* 内存环（临界区保护） */
static RS_KERNEL_LOG gRing[RS_SVC_LOGRING_CAP];
static RS_U32        gRingHead  = 0;
static RS_U32        gRingCount = 0;

/* ------------------------------------------------------------------ */
/* RS_WCHAR（UTF-16 语义）→ UTF-8。ASCII 域直拷；非 ASCII 经               */
/* WideCharToMultiByte（Win32 自带）。失败/超长截断保 NUL——日志面宁截      */
/* 不丢（与内核侧取舍一致）。                                            */
/* ------------------------------------------------------------------ */
static void
SvcLogWideToUtf8(char *dst, size_t cap, const RS_WCHAR *src)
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
        /* 病态输入（半截代理对等）：退化逐字符直拷 ASCII 域，其余 '?'
         * ——日志面宁糙不丢 */
        size_t i;

        for (i = 0; src[i] != 0 && i + 1 < cap; i++) {
            dst[i] = src[i] < 0x80 ? (char)src[i] : '?';
        }
        dst[i] = '\0';
    }
}

/* ------------------------------------------------------------------ */
/* 当日日志文件按日换开：date 形如 "YYYY-MM-DD"（本地时间）。已开同日        */
/* 文件直接返回 1；换日/首开关旧开新。失败返回 0（日志面失败不致命——         */
/* 服务照跑，本轮条目丢文件落点只进内存环，记不了日志的困境成文）。          */
/* 调用方须持 gLogLock。                                                  */
/* ------------------------------------------------------------------ */
static int
SvcLogEnsureFileLocked(const char *date)
{
    WCHAR path[MAX_PATH];
    char  pathUtf8[MAX_PATH * 2];
    WCHAR wdate[16];
    size_t i;

    if (strcmp(gFileDate, date) == 0 && rs_log_is_open(&gFileLog)) {
        return 1;
    }

    rs_log_close(&gFileLog);
    gFileDate[0] = '\0';

    /* 路径：gLogsDir + '\' + <date>.log（宽串拼接，转 UTF-8 喂
     * rs_log_open 的窄串 fopen——ASCII 域无损） */
    for (i = 0; date[i] != '\0' && i < 10; i++) {
        wdate[i] = (WCHAR)(unsigned char)date[i];
    }
    wdate[i] = L'\0';

    if (wcscpy_s(path, MAX_PATH, gLogsDir) != 0 ||
        wcscat_s(path, MAX_PATH, L"\\") != 0 ||
        wcscat_s(path, MAX_PATH, wdate) != 0 ||
        wcscat_s(path, MAX_PATH, L".log") != 0) {
        return 0;
    }
    SvcLogWideToUtf8(pathUtf8, sizeof(pathUtf8), (const RS_WCHAR *)path);

    if (!rs_log_open(&gFileLog, pathUtf8)) {
        return 0;
    }
    strcpy_s(gFileDate, sizeof(gFileDate), date);
    return 1;
}

/* 取本地当前日期串（YYYY-MM-DD）；与 RsLog 时间戳同源（本地时间） */
static void
SvcLogToday(char out[16])
{
    SYSTEMTIME st;

    GetLocalTime(&st);
    sprintf_s(out, 16, "%04u-%02u-%02u",
              (unsigned int)st.wYear, (unsigned int)st.wMonth,
              (unsigned int)st.wDay);
}

/* ------------------------------------------------------------------ */
/* 内核条目 → 文件行 + 内存环（拉取线程内调用）。直接格式化 RS_KERNEL_LOG    */
/* ——无中间表示（issue 明令不做二次转换）。                                */
/* ------------------------------------------------------------------ */
static void
SvcLogEmitKernelEntry(const RS_KERNEL_LOG *e)
{
    char date[16];
    char procUtf8[RS_PROCESS_MAX * 2];
    char tgtUtf8[RS_TARGET_MAX * 2];
    char line[RS_PROCESS_MAX * 2 + RS_TARGET_MAX * 2 + 128];

    EnterCriticalSection(&gLogLock);

    /* 内存环：满覆最老（与内核环同取舍） */
    if (gRingCount < RS_SVC_LOGRING_CAP) {
        gRing[(gRingHead + gRingCount) % RS_SVC_LOGRING_CAP] = *e;
        gRingCount++;
    } else {
        gRing[gRingHead] = *e;
        gRingHead = (gRingHead + 1) % RS_SVC_LOGRING_CAP;
    }

    /* 文件行 */
    SvcLogToday(date);
    if (SvcLogEnsureFileLocked(date)) {
        SvcLogWideToUtf8(procUtf8, sizeof(procUtf8), e->process);
        SvcLogWideToUtf8(tgtUtf8,  sizeof(tgtUtf8),  e->target);
        sprintf_s(line, sizeof(line), "k\t%llu\t%lu\t%lu\t%lu\t%lu\t%s\t%s",
                  (unsigned long long)e->serial,
                  (unsigned long)e->kind,
                  (unsigned long)e->op,
                  (unsigned long)e->action,
                  (unsigned long)e->processId,
                  procUtf8, tgtUtf8);
        (void)rs_log_write(&gFileLog, line);
    }

    LeaveCriticalSection(&gLogLock);
}

void
SvcLogEvent(const char *fmt, ...)
{
    char    date[16];
    char    body[1024];
    char    line[1100];
    va_list ap;

    if (!gLogInit || fmt == NULL) {
        return;
    }

    va_start(ap, fmt);
    vsprintf_s(body, sizeof(body), fmt, ap);
    va_end(ap);

    EnterCriticalSection(&gLogLock);
    SvcLogToday(date);
    if (SvcLogEnsureFileLocked(date)) {
        sprintf_s(line, sizeof(line), "svc\t%s", body);
        (void)rs_log_write(&gFileLog, line);
    }
    LeaveCriticalSection(&gLogLock);
}

RS_U32
SvcLogRingPull(RS_U64 cursor, RS_KERNEL_LOG *out, RS_U32 maxCount)
{
    RS_U32 i;
    RS_U32 n = 0;

    if (out == NULL || maxCount == 0) {
        return 0;
    }

    EnterCriticalSection(&gLogLock);
    for (i = 0; i < gRingCount && n < maxCount; i++) {
        RS_U32 idx = (gRingHead + i) % RS_SVC_LOGRING_CAP;

        if (gRing[idx].serial > cursor) {
            out[n++] = gRing[idx];
        }
    }
    LeaveCriticalSection(&gLogLock);
    return n;
}

/* ------------------------------------------------------------------ */
/* 拉取线程：~1s 一批。游标从 0 起（从头拉——服务启动时环内已有的条目        */
/* 全量收入；重连后内核环随驱动卸载清空重编，游标语义由内核的「落后从         */
/* 最老续给」兜住）。                                                     */
/* ------------------------------------------------------------------ */
static DWORD WINAPI
SvcLogPullMain(LPVOID param)
{
    RS_U64 cursor = 0;

    (void)param;

    while (WaitForSingleObject(gStopEvent, 0) == WAIT_TIMEOUT && !gLogExit) {
        struct {
            RS_U32 msgType;
            RS_U32 pad;
            RS_U64 cursor;
        } req;
        RS_LOG_BATCH batch;
        DWORD        bytes = 0;
        RS_U32       i;

        req.msgType = RS_MSG_LOG_PULL;
        req.pad     = 0;
        req.cursor  = cursor;

        if (SvcDriverSend(&req, sizeof(req), &batch, sizeof(batch), &bytes) &&
            bytes >= sizeof(RS_LOG_BATCH)) {
            /* 条数域钳制：契约外 count 不全信（内核是自家驱动，但走线
             * 数据按惯例校验——count 超容量即病态应答，丢弃本批） */
            RS_U32 count = batch.count;

            if (count > RS_LOG_BATCH_MAX) {
                count = 0;
            }
            for (i = 0; i < count; i++) {
                SvcLogEmitKernelEntry(&batch.entries[i]);
            }
            if (count > 0 && batch.nextCursor != 0) {
                cursor = batch.nextCursor;
            }
            /* nextCursor==0 = 本批为空/暂无更多：游标不动（KLog.c 语义） */
        }
        /* 未连接/拉取失败：静默等下周期——连接成败事件由 SvcDriver 记 */

        if (WaitForSingleObject(gStopEvent, RS_LOG_PULL_INTERVAL_MS) == WAIT_OBJECT_0) {
            break;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 中断时间 → Unix epoch 秒（契约注释细化，issue #10）。                    */
/* 锚：启动时一次性采样差值 gBootEpoch100ns = FileTime(UTC 100ns) −       */
/* QueryInterruptTime(100ns)。之后任意中断时间计数 + 锚即得 FileTime      */
/* 刻度 UTC，再减 epoch 偏移（11644473600 秒 × 10^7）换 Unix 秒。          */
/* 采样误差为 QueryInterruptTime 与 GetSystemTimeAsFileTime 两调用间的      */
/* 往返（微秒~毫秒级）——日志时间戳语义容差充裕，不做双采样夹逼。            */
/* ------------------------------------------------------------------ */
static RS_U64 gBootEpoch100ns = 0;

RS_U64
SvcLogInterruptToEpochSec(RS_U64 interruptTime100ns)
{
    RS_U64 fileTime100ns;
    RS_U64 unixSec;

    /* 锚未立（SvcLogStart 未跑/采样失败）：按 0 上桌——病态好于错时 */
    if (gBootEpoch100ns == 0) {
        return 0;
    }
    fileTime100ns = interruptTime100ns + gBootEpoch100ns;
    /* 1601→1970 偏移 11644473600 秒；早于 1970（计数病态）按 0 */
    if (fileTime100ns < (RS_U64)11644473600ull * 10000000ull) {
        return 0;
    }
    unixSec = (fileTime100ns - (RS_U64)11644473600ull * 10000000ull) / 10000000ull;
    return unixSec;
}

/* QueryInterruptTime 的解析（头注成文——链接面陷阱，CI windows-user
 * 曾在此红过一次）：该 API 的文档库是 Mincore.lib，kernel32.lib 里
 * 没有它的导入符号——直链即 LNK2019（__imp_QueryInterruptTime
 * unresolved）。服务不引非常态库（Mincore.lib 是 umbrella 拆分库，
 * 产品与内核同名的 kernel32.dll 才是落点），按 Win32 惯例动态解析：
 * GetModuleHandleW(L"kernel32.dll") + GetProcAddress——kernel32 一定
 * 已加载（任何 Win32 进程都有它），失败即本计数源缺席（病态面：
 * 锚按 0 立，换算面病态 0 上桌，不影响拉取/落盘主面）。 */
typedef VOID(WINAPI *RS_QUERY_INTERRUPT_TIME_FN)(PULONGLONG);

static RS_QUERY_INTERRUPT_TIME_FN
SvcLogResolveQueryInterruptTime(void)
{
    HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    if (kernel32 == NULL) {
        return NULL;
    }
    return (RS_QUERY_INTERRUPT_TIME_FN)(void *)GetProcAddress(kernel32, "QueryInterruptTime");
}

/* 采样锚：FileTime 与 QueryInterruptTime 紧邻双取，差值即锚。
 * QueryInterruptTime 返回 VOID（realtimeapiset.h——内核同一计数源
 * 的用户态文档面，无失败通道）；病态面只剩计数为 0、倒挂或符号
 * 缺席（见 Resolve 头注），按锚 0 处理（换算面病态 0 上桌，
 * 不影响拉取/落盘主面）。 */
void
SvcLogResampleBootAnchor(void)
{
    FILETIME ft;
    ULONGLONG interrupt100ns = 0;
    RS_U64    fileTime100ns;
    RS_QUERY_INTERRUPT_TIME_FN queryInterruptTime;

    queryInterruptTime = SvcLogResolveQueryInterruptTime();
    if (queryInterruptTime == NULL) {
        gBootEpoch100ns = 0;
        return;
    }
    GetSystemTimeAsFileTime(&ft);
    queryInterruptTime(&interrupt100ns);
    fileTime100ns = ((RS_U64)ft.dwHighDateTime << 32) | (RS_U64)ft.dwLowDateTime;
    if (interrupt100ns == 0 || fileTime100ns <= (RS_U64)interrupt100ns) {
        gBootEpoch100ns = 0;
        return;
    }
    gBootEpoch100ns = fileTime100ns - (RS_U64)interrupt100ns;
}

int
SvcLogStart(void)
{
    gFileLog.fp = NULL;
    gRingHead   = 0;
    gRingCount  = 0;
    gFileDate[0] = '\0';
    SvcLogResampleBootAnchor();
    InitializeCriticalSection(&gLogLock);
    gLogInit = 1;
    gLogExit = 0;

    gLogThread = CreateThread(NULL, 0, SvcLogPullMain, NULL, 0, NULL);
    if (gLogThread == NULL) {
        gLogInit = 0;
        DeleteCriticalSection(&gLogLock);
        return 0;
    }
    return 1;
}

void
SvcLogStopPull(void)
{
    /* 拉取线程是驱动口发送面（SvcDriverSend）的用户——必须先于
     * SvcDriverStop 散（驱动停止会销发送面锁，锁后用以涉已销锁）。
     * 本函数只 join 拉取线程；文件面照开（SvcLogEvent 在收尾路径
     * 上仍能落盘，直至 SvcLogStop）。幂等。 */
    if (!gLogInit) {
        return;
    }
    if (gLogThread != NULL) {
        InterlockedExchange(&gLogExit, 1);
        WaitForSingleObject(gLogThread, 5000);
        CloseHandle(gLogThread);
        gLogThread = NULL;
    }
}

void
SvcLogStop(void)
{
    if (!gLogInit) {
        return;
    }

    SvcLogStopPull(); /* 幂等：正常路径下拉取线程已先散 */

    EnterCriticalSection(&gLogLock);
    rs_log_close(&gFileLog);
    gFileDate[0] = '\0';
    LeaveCriticalSection(&gLogLock);

    gLogInit = 0;
    DeleteCriticalSection(&gLogLock);
}
