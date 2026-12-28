/*
 * SvcUiPipe.c — \\.\pipe\RingSealUi 行协议服务端（issue #5，主界面对接面）。
 *
 * 协议契约成文于 common/RsProto.h 尾部——两端一份契约，本文件照它实现
 * 服务端，不改两处。词面：STATUS / RULES / LOG<n> / ALLOW|BLOCK|ASK /
 * DEL<serial> / CLIP<on|off|status>（issue #6 实装——#5 的占位已换真实现）/
 * CLIP_LOG<n> / CLIP_VIEW（issue #40 实装——剪贴板访问记录与内建剪贴板
 * 槽位查看）；响应以单独一行 END 收尾。
 *
 * 连接模型（issue 明定一次一个连接 + 请求/响应）：
 *   监听线程循环：建实例 → overlapped ConnectNamedPipe（stop 并听）→
 *   连接成立派连接线程伺候 → 等连接线程结束 → 回到建实例。等待期间
 *   新客户端 CreateFile 得 ERROR_PIPE_BUSY——主界面侧的退避重连是它的
 *   客户端单的事。连接线程内逐行读请求、逐条响应；对端断开/写失败即
 *   收管退出。
 *
 * 行读：管是字节流（PIPE_TYPE_BYTE——行协议天然流式，消息模式无增益），
 * 累计缓冲按 \n 切行；行上限 4KB（契约内最重的 ALLOW 行在 2KB 内），
 * 超长按协议病态断连。读是 overlapped + stop 切片等——服务停止时在途
 * 读被 CancelIo 收口，连接线程不死等。
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h> /* strtol/_strtoui64 的文档头是 stdlib.h——显式包含，
                      * 不依赖传递链 */

#include "RsSvc.h"

#define RS_UI_LINE_MAX     4096u   /* 请求行上限（含 \n） */
#define RS_UI_READ_SLICE   200u    /* 读等待切片（毫秒） */

static HANDLE           gListenThread = NULL;
static HANDLE           gConnThread   = NULL;
static volatile LONG    gUiExit       = 0;

/* ------------------------------------------------------------------ */
/* 宽串（RS_WCHAR）→ UTF-8（与 SvcLog 同款转换；日志面宁截不丢）           */
/* ------------------------------------------------------------------ */
static void
SvcUiWideToUtf8(char *dst, size_t cap, const RS_WCHAR *src)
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

/* UTF-8 → 宽串（RS_WCHAR 语义）。失败返回 0。 */
static int
SvcUiUtf8ToWide(RS_WCHAR *dst, size_t capChars, const char *src)
{
    int need;

    if (capChars == 0 || src == NULL) {
        return 0;
    }
    need = MultiByteToWideChar(CP_UTF8, 0, src, -1, (LPWSTR)dst, (int)capChars);
    if (need <= 0) {
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* 响应写：整段送出（含终行符 END）。失败/超时返回 0（对端已断）。            */
/* 管带 FILE_FLAG_OVERLAPPED——写必须走 overlapped 形（NULL 重叠结构在      */
/* overlapped 句柄上是契约外调用）。写死等对端不读会卡死连接线程——          */
/* 切片等待 + stop/gUiExit 复查 + 单次写总窗口封顶三保险收口。             */
/* ------------------------------------------------------------------ */
#define RS_UI_WRITE_SLICE_MS 200u
#define RS_UI_WRITE_TOTAL_MS 5000u

static int
SvcUiWriteStr(HANDLE pipe, HANDLE ioEvent, const char *s)
{
    DWORD len = (DWORD)strlen(s);

    while (len > 0) {
        OVERLAPPED ovl;
        DWORD      written = 0;
        DWORD      err;
        DWORD      waited  = 0;
        DWORD      waitRc;

        ResetEvent(ioEvent);
        memset(&ovl, 0, sizeof(ovl));
        ovl.hEvent = ioEvent;

        if (WriteFile(pipe, s, len, &written, &ovl)) {
            s   += written;
            len -= written;
            continue;
        }
        err = GetLastError();
        if (err != ERROR_IO_PENDING) {
            return 0;
        }
        for (;;) {
            waitRc = WaitForSingleObject(ioEvent, RS_UI_WRITE_SLICE_MS);
            if (waitRc == WAIT_OBJECT_0) {
                if (!GetOverlappedResult(pipe, &ovl, &written, FALSE)) {
                    return 0;
                }
                s   += written;
                len -= written;
                break;
            }
            if (waitRc != WAIT_TIMEOUT) {
                return 0;
            }
            if (gUiExit || WaitForSingleObject(gStopEvent, 0) == WAIT_OBJECT_0) {
                CancelIo(pipe);
                (void)GetOverlappedResult(pipe, &ovl, &written, TRUE);
                return 0;
            }
            waited += RS_UI_WRITE_SLICE_MS;
            if (waited >= RS_UI_WRITE_TOTAL_MS) {
                /* 对端 5 秒不读：按断连处理——连接线程不死等 */
                CancelIo(pipe);
                (void)GetOverlappedResult(pipe, &ovl, &written, TRUE);
                return 0;
            }
        }
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* 请求处理：一行请求 → 一段响应（多行 + END 终行符）。全程在连接线程内。    */
/* line 不含 \n。返回 0 表示连接当断（写失败）。                            */
/* ------------------------------------------------------------------ */

/* 切分 TAB 段：把 line 原地切成多段（\t 改写 \0），返回段数。 */
static int
SvcUiSplitTabs(char *line, char **fields, int maxFields)
{
    int  n = 0;
    char *p = line;

    fields[n++] = p;
    while (*p != '\0' && n < maxFields) {
        if (*p == '\t') {
            *p = '\0';
            fields[n++] = p + 1;
        }
        p++;
    }
    return n;
}

static int
SvcUiRespondStatus(HANDLE pipe, HANDLE ioEvent)
{
    RS_U32       mt = RS_MSG_RULES_STATS;
    RS_WIRE_STATS stats;
    DWORD        bytes = 0;
    char         buf[256];
    int          haveStats = 0;

    memset(&stats, 0, sizeof(stats));
    if (SvcDriverSend(&mt, sizeof(mt), &stats, sizeof(stats), &bytes) &&
        bytes >= sizeof(stats)) {
        haveStats = 1;
    }

    sprintf_s(buf, sizeof(buf), "%u\t%u\t%u\t%llu\t%llu\t%llu\t%llu\nEND\n",
              1u, /* running：能应答即在跑 */
              (unsigned int)(SvcDriverConnected() ? 1 : 0),
              (unsigned int)SvcRulesCount(),
              haveStats ? (unsigned long long)stats.fileAsks    : 0ull,
              haveStats ? (unsigned long long)stats.fileBlocked : 0ull,
              haveStats ? (unsigned long long)stats.netAsks     : 0ull,
              haveStats ? (unsigned long long)stats.netBlocked  : 0ull);
    return SvcUiWriteStr(pipe, ioEvent, buf);
}

static int
SvcUiRespondRules(HANDLE pipe, HANDLE ioEvent)
{
    RS_RULE *rules   = NULL;
    RS_U64  *serials = NULL;
    RS_U32   count;
    RS_U32   i;
    char     line[RS_PROCESS_MAX * 2 + RS_TARGET_MAX * 2 + 96];
    int      ok = 1;

    count = SvcRulesSnapshot(NULL, NULL, 0);
    if (count == 0) {
        return SvcUiWriteStr(pipe, ioEvent, "END\n");
    }

    rules   = (RS_RULE *)HeapAlloc(GetProcessHeap(), 0, count * sizeof(RS_RULE));
    serials = (RS_U64 *)HeapAlloc(GetProcessHeap(), 0, count * sizeof(RS_U64));
    if (rules == NULL || serials == NULL) {
        if (rules   != NULL) HeapFree(GetProcessHeap(), 0, rules);
        if (serials != NULL) HeapFree(GetProcessHeap(), 0, serials);
        return SvcUiWriteStr(pipe, ioEvent, "ERR\tout of memory\nEND\n");
    }

    SvcRulesSnapshot(rules, serials, count);

    for (i = 0; i < count && ok; i++) {
        char procUtf8[RS_PROCESS_MAX * 2];
        char tgtUtf8[RS_TARGET_MAX * 2];

        SvcUiWideToUtf8(procUtf8, sizeof(procUtf8), rules[i].process);
        SvcUiWideToUtf8(tgtUtf8,  sizeof(tgtUtf8),  rules[i].target);
        sprintf_s(line, sizeof(line), "%llu\t%lu\t%lu\t%s\t%s\t%lu\n",
                  (unsigned long long)serials[i],
                  (unsigned long)rules[i].action,
                  (unsigned long)rules[i].kind,
                  procUtf8, tgtUtf8,
                  (unsigned long)rules[i].flags);
        ok = SvcUiWriteStr(pipe, ioEvent, line);
    }
    if (ok) {
        ok = SvcUiWriteStr(pipe, ioEvent, "END\n");
    }

    HeapFree(GetProcessHeap(), 0, rules);
    HeapFree(GetProcessHeap(), 0, serials);
    return ok;
}

static int
SvcUiRespondLog(HANDLE pipe, HANDLE ioEvent, const char *nstr)
{
    RS_KERNEL_LOG *entries = NULL;
    RS_U32         want    = 50;
    RS_U32         total;
    RS_U32         i;
    int            ok = 1;
    char           line[RS_PROCESS_MAX * 2 + RS_TARGET_MAX * 2 + 128];

    if (nstr != NULL && nstr[0] != '\0') {
        char *end = NULL;
        long  v   = strtol(nstr, &end, 10);

        if (end != nstr && v > 0) {
            want = (unsigned long)v > RS_UI_LOGPULL_MAX
                   ? RS_UI_LOGPULL_MAX : (RS_U32)v;
        }
    }
    if (want > RS_UI_LOGPULL_MAX) {
        want = RS_UI_LOGPULL_MAX;
    }

    entries = (RS_KERNEL_LOG *)HeapAlloc(GetProcessHeap(), 0,
                                         sizeof(RS_KERNEL_LOG) * RS_SVC_LOGRING_CAP);
    if (entries == NULL) {
        return SvcUiWriteStr(pipe, ioEvent, "ERR\tout of memory\nEND\n");
    }

    /* 最近 n 条：全量快照（serial > 0 即全环）后取尾部——环容量 2048，
     * 快照成本微不足道；「最近」语义比游标语义贴合 issue 词面 */
    total = SvcLogRingPull(0, entries, RS_SVC_LOGRING_CAP);
    if (total > want) {
        i = total - want;
    } else {
        i = 0;
    }

    for (; i < total && ok; i++) {
        char procUtf8[RS_PROCESS_MAX * 2];
        char tgtUtf8[RS_TARGET_MAX * 2];
        RS_U64 epochSec;

        SvcUiWideToUtf8(procUtf8, sizeof(procUtf8), entries[i].process);
        SvcUiWideToUtf8(tgtUtf8,  sizeof(tgtUtf8),  entries[i].target);
        /* time 上桌前换算墙钟（契约注释细化，issue #10：Unix epoch 秒）：
         * bootEpoch100ns + 100ns 计数 / 10^7；中断时间早于 1970（计数器
         * 病态）按 0 上桌。字段序同 RS_KERNEL_LOG 声明序：serial time
         * pid kind op action process target（契约成文） */
        epochSec = SvcLogInterruptToEpochSec(entries[i].time);
        sprintf_s(line, sizeof(line), "%llu\t%llu\t%lu\t%lu\t%lu\t%lu\t%s\t%s\n",
                  (unsigned long long)entries[i].serial,
                  (unsigned long long)epochSec,
                  (unsigned long)entries[i].processId,
                  (unsigned long)entries[i].kind,
                  (unsigned long)entries[i].op,
                  (unsigned long)entries[i].action,
                  procUtf8, tgtUtf8);
        ok = SvcUiWriteStr(pipe, ioEvent, line);
    }
    if (ok) {
        ok = SvcUiWriteStr(pipe, ioEvent, "END\n");
    }

    HeapFree(GetProcessHeap(), 0, entries);
    return ok;
}

/* ALLOW|BLOCK|ASK<TAB>file|net<TAB>进程<TAB>目标[TAB>prefix|wildcard] */
static int
SvcUiHandleRuleAdd(HANDLE pipe, HANDLE ioEvent, const char *verb, char *line)
{
    char   *fields[5];
    int     nf;
    RS_U32  action;
    RS_U32  kind;
    RS_U32  flags = 0;
    RS_WCHAR process[RS_PROCESS_MAX];
    RS_WCHAR target[RS_TARGET_MAX];
    RS_U64   serial = 0;

    nf = SvcUiSplitTabs(line, fields, 5);
    /* fields[0]=verb，需要至少 4 段（verb/kind/process/target），第 5 段可选 */
    if (nf < 4 || fields[1][0] == '\0' || fields[2][0] == '\0' || fields[3][0] == '\0') {
        return SvcUiWriteStr(pipe, ioEvent, "ERR\tbad arguments\nEND\n");
    }

    if (strcmp(fields[1], "file") == 0) {
        kind = RS_KIND_FILE;
    } else if (strcmp(fields[1], "net") == 0) {
        kind = RS_KIND_NET;
    } else {
        return SvcUiWriteStr(pipe, ioEvent, "ERR\tkind must be file|net\nEND\n");
    }

    if (nf >= 5 && fields[4][0] != '\0') {
        if (strcmp(fields[4], "prefix") == 0) {
            flags = RS_RULE_PREFIX;
        } else if (strcmp(fields[4], "wildcard") == 0) {
            flags = RS_RULE_WILDCARD;
        } else {
            return SvcUiWriteStr(pipe, ioEvent, "ERR\tflags must be prefix|wildcard\nEND\n");
        }
    }

    if (strcmp(verb, "ALLOW") == 0) {
        action = RS_ACTION_ALLOW;
    } else if (strcmp(verb, "BLOCK") == 0) {
        action = RS_ACTION_BLOCK;
    } else {
        action = RS_ACTION_ASK;
    }

    if (!SvcUiUtf8ToWide(process, RS_PROCESS_MAX, fields[2]) ||
        !SvcUiUtf8ToWide(target,  RS_TARGET_MAX,  fields[3])) {
        return SvcUiWriteStr(pipe, ioEvent, "ERR\tbad encoding\nEND\n");
    }

    /* net 类精确形走域名解析展开面（issue #39）：域名形目标经
     * GetAddrInfoW 解析落等价 ip:port 规则，解析失败/畸形词如实
     * 报 ERR——不落静默空规则（用户加「example.com:443」必须要么
     * 生效要么看到错，不能 UI 报 OK 内核当无规则）。
     * 通配/prefix 与 file 类仍走直入面。 */
    if (kind == RS_KIND_NET && flags == 0) {
        if (!SvcRulesNetAddTarget(action, (const WCHAR *)process,
                                  (const WCHAR *)target, flags)) {
            return SvcUiWriteStr(pipe, ioEvent,
                                 "ERR\tnet target resolve failed or malformed\nEND\n");
        }
        return SvcUiWriteStr(pipe, ioEvent, "OK\nEND\n");
    }

    if (!SvcRulesAddRule(action, kind, (const WCHAR *)process,
                         (const WCHAR *)target, flags, &serial)) {
        return SvcUiWriteStr(pipe, ioEvent, "ERR\trule rejected\nEND\n");
    }
    return SvcUiWriteStr(pipe, ioEvent, "OK\nEND\n");
}

static int
SvcUiHandleDel(HANDLE pipe, HANDLE ioEvent, char *line)
{
    char    *fields[2];
    int      nf;
    RS_U64   serial;
    char    *end = NULL;

    nf = SvcUiSplitTabs(line, fields, 2);
    if (nf < 2 || fields[1][0] == '\0') {
        return SvcUiWriteStr(pipe, ioEvent, "ERR\tmissing serial\nEND\n");
    }
    serial = (RS_U64)_strtoui64(fields[1], &end, 10);
    if (end == fields[1] || serial == 0) {
        return SvcUiWriteStr(pipe, ioEvent, "ERR\tbad serial\nEND\n");
    }
    if (!SvcRulesDeleteBySerial(serial)) {
        return SvcUiWriteStr(pipe, ioEvent, "ERR\tnot found\nEND\n");
    }
    return SvcUiWriteStr(pipe, ioEvent, "OK\nEND\n");
}

/* CLIP_LOG<TAB>n（issue #40 实装）：剪贴板访问记录——SvcClip 事件小环
 * 快照，每行 time<TAB>type<TAB>process<TAB>pid，末行 END。n 语义与
 * LOG 同口径（缺失/0/非数字按默认 50，上限 RS_UI_LOGPULL_MAX）。 */
static int
SvcUiRespondClipLog(HANDLE pipe, HANDLE ioEvent, const char *nstr)
{
    RS_CLIP_LOG_ROW *rows = NULL;
    RS_U32           want = 50;
    RS_U32           total;
    RS_U32           i;
    int              ok = 1;
    char             line[RS_PROCESS_MAX * 2 + 96];

    if (nstr != NULL && nstr[0] != '\0') {
        char *end = NULL;
        long  v   = strtol(nstr, &end, 10);

        if (end != nstr && v > 0) {
            want = (unsigned long)v > RS_UI_LOGPULL_MAX
                   ? RS_UI_LOGPULL_MAX : (RS_U32)v;
        }
    }

    rows = (RS_CLIP_LOG_ROW *)HeapAlloc(GetProcessHeap(), 0,
                                        sizeof(RS_CLIP_LOG_ROW) * RS_UI_LOGPULL_MAX);
    if (rows == NULL) {
        return SvcUiWriteStr(pipe, ioEvent, "ERR\tout of memory\nEND\n");
    }

    /* 「最近 n 条」：环内现存全量快照后取尾部（环容量 64 < 上限 256，
     * 快照成本微不足道；与 LOG 词条同口径成文） */
    total = SvcClipLogPull(rows, RS_UI_LOGPULL_MAX);
    if (total > want) {
        i = total - want;
    } else {
        i = 0;
    }

    for (; i < total && ok; i++) {
        char procUtf8[RS_PROCESS_MAX * 2];

        SvcUiWideToUtf8(procUtf8, sizeof(procUtf8), rows[i].process);
        sprintf_s(line, sizeof(line), "%llu\t%s\t%s\t%lu\n",
                  (unsigned long long)rows[i].timeEpochSec,
                  rows[i].isCtrlV ? "ctrlv" : "writer",
                  procUtf8,
                  (unsigned long)rows[i].pid);
        ok = SvcUiWriteStr(pipe, ioEvent, line);
    }
    if (ok) {
        ok = SvcUiWriteStr(pipe, ioEvent, "END\n");
    }

    HeapFree(GetProcessHeap(), 0, rows);
    return ok;
}

/* CLIP_VIEW（issue #40 实装）：内建剪贴板槽位——每行
 * idx<TAB>time<TAB>process，末行 END。环空（未开接管/尚无拷贝）
 * 一行不给——如实空态（契约成文）。 */
static int
SvcUiRespondClipView(HANDLE pipe, HANDLE ioEvent)
{
    RS_CLIP_VIEW_ROW rows[8]; /* 环容量上限即 8（RS_CLIP_RING_CAP）——
                               * 栈上定长，免堆分配 */
    RS_U32           total;
    RS_U32           i;
    int              ok = 1;
    char             line[RS_PROCESS_MAX * 2 + 96];

    total = SvcClipViewPull(rows, 8);

    for (i = 0; i < total && ok; i++) {
        char writerUtf8[RS_PROCESS_MAX * 2];

        SvcUiWideToUtf8(writerUtf8, sizeof(writerUtf8), rows[i].writer);
        sprintf_s(line, sizeof(line), "%lu\t%llu\t%s\n",
                  (unsigned long)rows[i].idx,
                  (unsigned long long)rows[i].timeEpochSec,
                  writerUtf8);
        ok = SvcUiWriteStr(pipe, ioEvent, line);
    }
    if (ok) {
        ok = SvcUiWriteStr(pipe, ioEvent, "END\n");
    }
    return ok;
}

/* CLIP<TAB>on|off|status（issue #6 实装）：on/off 翻开关（持久化
 * config.tsv + 日志 + 推送弹框 CLIP_MODE）回 OK；status 回一行 1|0。 */
static int
SvcUiHandleClip(HANDLE pipe, HANDLE ioEvent, char *line)
{
    char *fields[2];
    int   nf;

    nf = SvcUiSplitTabs(line, fields, 2);
    if (nf < 2 || fields[1][0] == '\0') {
        return SvcUiWriteStr(pipe, ioEvent, "ERR\tclip needs on|off|status\nEND\n");
    }

    if (strcmp(fields[1], "status") == 0) {
        char buf[32];

        sprintf_s(buf, sizeof(buf), "%u\nEND\n",
                  (unsigned int)(SvcClipStatus() ? 1 : 0));
        return SvcUiWriteStr(pipe, ioEvent, buf);
    }

    if (strcmp(fields[1], "on") == 0 || strcmp(fields[1], "off") == 0) {
        int on = (fields[1][0] == 'o' && fields[1][1] == 'n') ? 1 : 0;

        (void)SvcClipSetMode(on);
        /* 推送弹框 CLIP_MODE（常驻开关事实源——弹框未连接时不动作，
         * 上线 REGISTER 路径会补推当前值） */
        (void)SvcPopupNotifyClipMode((RS_U32)SvcClipStatus());
        return SvcUiWriteStr(pipe, ioEvent, "OK\nEND\n");
    }

    return SvcUiWriteStr(pipe, ioEvent, "ERR\tclip needs on|off|status\nEND\n");
}

/* 单条请求分派。line 会被原地切碎（SvcUiSplitTabs 语义）——词面比较先行。 */
static int
SvcUiHandleRequest(HANDLE pipe, HANDLE ioEvent, char *line)
{
    /* 无参词面整串匹配 */
    if (strcmp(line, "STATUS") == 0) {
        return SvcUiRespondStatus(pipe, ioEvent);
    }
    if (strcmp(line, "RULES") == 0) {
        return SvcUiRespondRules(pipe, ioEvent);
    }

    /* 带参词面前缀匹配：词面须以 TAB 与参数分隔（LOGOUT 之类不会误中 LOG） */
    if (strncmp(line, "LOG", 3) == 0 && (line[3] == '\t' || line[3] == '\0')) {
        const char *nstr = line[3] == '\t' ? line + 4 : NULL;
        return SvcUiRespondLog(pipe, ioEvent, nstr);
    }
    if ((strncmp(line, "ALLOW\t", 6) == 0) ||
        (strncmp(line, "BLOCK\t", 6) == 0) ||
        (strncmp(line, "ASK\t",   4) == 0)) {
        /* 复制一份再切：verb 与字段共用同一行缓冲 */
        char  copy[RS_UI_LINE_MAX];
        char  verb[8];
        char *tab = strchr(line, '\t');
        size_t vlen = (size_t)(tab - line);

        if (vlen >= sizeof(verb)) {
            return SvcUiWriteStr(pipe, ioEvent, "ERR\tbad verb\nEND\n");
        }
        memcpy(verb, line, vlen);
        verb[vlen] = '\0';
        strcpy_s(copy, sizeof(copy), line);
        return SvcUiHandleRuleAdd(pipe, ioEvent, verb, copy);
    }
    if (strncmp(line, "DEL\t", 4) == 0) {
        char copy[RS_UI_LINE_MAX];

        strcpy_s(copy, sizeof(copy), line);
        return SvcUiHandleDel(pipe, ioEvent, copy);
    }
    /* CLIP_LOG / CLIP_VIEW 必须先于 CLIP 前缀匹配——两者都以 "CLIP"
     * 起头，次序颠倒则 CLIP_LOG 被当 CLIP 的非法参数处理（issue #40
     * 成文次序）。 */
    if (strncmp(line, "CLIP_LOG", 8) == 0 && (line[8] == '\t' || line[8] == '\0')) {
        const char *nstr = line[8] == '\t' ? line + 9 : NULL;
        return SvcUiRespondClipLog(pipe, ioEvent, nstr);
    }
    if (strcmp(line, "CLIP_VIEW") == 0) {
        return SvcUiRespondClipView(pipe, ioEvent);
    }
    if (strncmp(line, "CLIP", 4) == 0 && (line[4] == '\t' || line[4] == '\0')) {
        /* 剪贴板接管开关（issue #6 实装——#5 的 not implemented 占位
         * 已换真实现）。复制一份再切：SplitTabs 原地切碎语义 */
        char copy[RS_UI_LINE_MAX];

        strcpy_s(copy, sizeof(copy), line);
        return SvcUiHandleClip(pipe, ioEvent, copy);
    }

    return SvcUiWriteStr(pipe, ioEvent, "ERR\tunknown request\nEND\n");
}

/* ------------------------------------------------------------------ */
/* 连接线程：逐行读、逐条响应。行累计缓冲按 \n 切；overlapped 读 + stop      */
/* 切片等。对端断开/写失败/行超长即收管退出。                              */
/* ------------------------------------------------------------------ */
typedef struct RS_UI_CONN_CTX {
    HANDLE pipe;
} RS_UI_CONN_CTX;

static DWORD WINAPI
SvcUiConnMain(LPVOID param)
{
    RS_UI_CONN_CTX *ctx = (RS_UI_CONN_CTX *)param;
    HANDLE          pipe;
    HANDLE          ioEvent = NULL;
    char            accum[RS_UI_LINE_MAX];
    DWORD           accumLen = 0;
    int             alive = 1;

    pipe = ctx->pipe;
    HeapFree(GetProcessHeap(), 0, ctx);
    ctx = NULL;

    ioEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (ioEvent == NULL) {
        CloseHandle(pipe);
        return 0;
    }

    while (alive && WaitForSingleObject(gStopEvent, 0) == WAIT_TIMEOUT && !gUiExit) {
        OVERLAPPED ovl;
        char       chunk[512];
        DWORD      bytes = 0;
        DWORD      err;
        DWORD      waitRc;
        int        gotData = 0;

        ResetEvent(ioEvent);
        memset(&ovl, 0, sizeof(ovl));
        ovl.hEvent = ioEvent;

        if (ReadFile(pipe, chunk, sizeof(chunk), &bytes, &ovl)) {
            gotData = 1;
        } else {
            err = GetLastError();
            if (err != ERROR_IO_PENDING) {
                break; /* 对端断开/管病态 */
            }
            for (;;) {
                waitRc = WaitForSingleObject(ioEvent, RS_UI_READ_SLICE);
                if (waitRc == WAIT_OBJECT_0) {
                    if (!GetOverlappedResult(pipe, &ovl, &bytes, FALSE) || bytes == 0) {
                        alive = 0;
                    } else {
                        gotData = 1;
                    }
                    break;
                }
                if (waitRc != WAIT_TIMEOUT) {
                    alive = 0;
                    break;
                }
                if (WaitForSingleObject(gStopEvent, 0) == WAIT_OBJECT_0 || gUiExit) {
                    CancelIo(pipe);
                    (void)GetOverlappedResult(pipe, &ovl, &bytes, TRUE);
                    alive = 0;
                    break;
                }
            }
        }

        if (!gotData) {
            continue;
        }

        /* 累计 + 按 \n 切行（一行一条请求） */
        {
            DWORD off = 0;

            while (off < bytes) {
                DWORD room = RS_UI_LINE_MAX - accumLen - 1;
                DWORD take = bytes - off;
                DWORD i;
                int   eol = -1;

                /* 本段内找首个 \n */
                for (i = 0; i < take; i++) {
                    if (chunk[off + i] == '\n') {
                        eol = (int)i;
                        break;
                    }
                }

                if (eol < 0) {
                    /* 无换行：累计；超长即协议病态断连 */
                    if (take >= room) {
                        alive = 0;
                        break;
                    }
                    memcpy(accum + accumLen, chunk + off, take);
                    accumLen += take;
                    off += take;
                } else {
                    DWORD segLen = (DWORD)eol;

                    if (accumLen + segLen >= RS_UI_LINE_MAX - 1) {
                        alive = 0;
                        break;
                    }
                    memcpy(accum + accumLen, chunk + off, segLen);
                    accumLen += segLen;
                    accum[accumLen] = '\0';
                    /* \r\n 兼容：尾 \r 剥掉（契约是 \n，宽容 \r\n——
                     * 主界面是人写的客户端，宽容方向在服务端） */
                    if (accumLen > 0 && accum[accumLen - 1] == '\r') {
                        accum[accumLen - 1] = '\0';
                    }
                    if (accum[0] != '\0') {
                        if (!SvcUiHandleRequest(pipe, ioEvent, accum)) {
                            alive = 0;
                            break;
                        }
                    }
                    accumLen = 0;
                    off += segLen + 1;
                }
            }
        }
    }

    CloseHandle(ioEvent);
    DisconnectNamedPipe(pipe);
    CloseHandle(pipe);
    return 0;
}

/* ------------------------------------------------------------------ */
/* 监听线程：建实例 → 等连接 → 派连接线程 → 等它结束 → 循环。一次一个        */
/* 连接（issue 明定）。                                                   */
/* ------------------------------------------------------------------ */
static DWORD WINAPI
SvcUiListenMain(LPVOID param)
{
    (void)param;

    while (WaitForSingleObject(gStopEvent, 0) == WAIT_TIMEOUT && !gUiExit) {
        HANDLE       pipe;
        HANDLE       connEvent = NULL;
        OVERLAPPED   ovl;
        DWORD        err;
        DWORD        waitRc;
        int          connected = 0;
        RS_UI_CONN_CTX *ctx;

        pipe = CreateNamedPipeW(
            L"\\\\.\\pipe\\RingSealUi",
            PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_WAIT,
            1,                  /* 一次一个连接（issue 明定） */
            RS_UI_LINE_MAX * 2,
            RS_UI_LINE_MAX * 2,
            0,
            NULL);
        if (pipe == INVALID_HANDLE_VALUE) {
            SvcLogEvent("svc ui pipe create failed err=%lu", GetLastError());
            if (WaitForSingleObject(gStopEvent, 1000) == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }

        connEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (connEvent == NULL) {
            CloseHandle(pipe);
            break;
        }

        memset(&ovl, 0, sizeof(ovl));
        ovl.hEvent = connEvent;

        if (!ConnectNamedPipe(pipe, &ovl)) {
            err = GetLastError();
            if (err == ERROR_PIPE_CONNECTED) {
                connected = 1;
            } else if (err != ERROR_IO_PENDING) {
                CloseHandle(connEvent);
                CloseHandle(pipe);
                continue;
            }
        } else {
            connected = 1;
        }

        while (!connected) {
            DWORD bytes = 0;

            waitRc = WaitForSingleObject(connEvent, RS_UI_READ_SLICE);
            if (waitRc == WAIT_OBJECT_0) {
                if (GetOverlappedResult(pipe, &ovl, &bytes, FALSE)) {
                    connected = 1;
                }
                break;
            }
            if (waitRc != WAIT_TIMEOUT) {
                break;
            }
            if (WaitForSingleObject(gStopEvent, 0) == WAIT_OBJECT_0 || gUiExit) {
                CancelIo(pipe);
                {
                    DWORD dummy = 0;
                    (void)GetOverlappedResult(pipe, &ovl, &dummy, TRUE);
                }
                break;
            }
        }
        CloseHandle(connEvent);

        if (!connected) {
            CloseHandle(pipe);
            if (gUiExit || WaitForSingleObject(gStopEvent, 0) == WAIT_OBJECT_0) {
                break;
            }
            continue;
        }

        SvcLogEvent("svc ui client connected");

        ctx = (RS_UI_CONN_CTX *)HeapAlloc(GetProcessHeap(), 0, sizeof(*ctx));
        if (ctx == NULL) {
            DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
            continue;
        }
        ctx->pipe = pipe;

        gConnThread = CreateThread(NULL, 0, SvcUiConnMain, ctx, 0, NULL);
        if (gConnThread == NULL) {
            HeapFree(GetProcessHeap(), 0, ctx);
            DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
            continue;
        }

        /* 一次一个连接：连接线程活着期间不接受下一连接（对端得
         * ERROR_PIPE_BUSY）。切片等待以便 stop 时转入携柄收口路径——
         * 连接线程的在途读由 stop/gUiExit 切片复查 + CancelIo 收敛，
         * 正常秒级内退出。 */
        for (;;) {
            waitRc = WaitForSingleObject(gConnThread, RS_UI_READ_SLICE);
            if (waitRc == WAIT_OBJECT_0) {
                CloseHandle(gConnThread);
                gConnThread = NULL;
                break;
            }
            if (waitRc != WAIT_TIMEOUT ||
                gUiExit ||
                WaitForSingleObject(gStopEvent, 0) == WAIT_OBJECT_0) {
                /* stop 收口路径：线程句柄留置 gConnThread 交 Stop 路径
                 * 兜底 join——所有权全程在监听线程/Stop 之间单向移交，
                 * 不写两遍 */
                break;
            }
        }
        if (waitRc == WAIT_OBJECT_0) {
            SvcLogEvent("svc ui client disconnected");
        }
    }
    return 0;
}

int
SvcUiPipeStart(void)
{
    gUiExit = 0;
    gListenThread = CreateThread(NULL, 0, SvcUiListenMain, NULL, 0, NULL);
    if (gListenThread == NULL) {
        return 0;
    }
    return 1;
}

void
SvcUiPipeStop(void)
{
    if (gListenThread == NULL) {
        return;
    }

    InterlockedExchange(&gUiExit, 1);

    /* 监听线程可能在等连接/等连接线程结束；切片等待语义保证它在
     * gUiExit 置位后秒级内循环到出口 */
    WaitForSingleObject(gListenThread, 10000);
    CloseHandle(gListenThread);
    gListenThread = NULL;

    /* 监听线程已尽：gConnThread 所有权在此——若监听线程走时连接线程
     * 仍在（携柄收口路径），兜底 join 它。此时无并发写者，读写安全。 */
    if (gConnThread != NULL) {
        WaitForSingleObject(gConnThread, 5000);
        CloseHandle(gConnThread);
        gConnThread = NULL;
    }
}
