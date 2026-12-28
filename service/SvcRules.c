/*
 * SvcRules.c — 规则表（服务侧带 serial）+ rules.tsv 持久化 + 内核全量同步
 * （issue #5）。
 *
 * serial 语义（RsSvc.h 已明）：服务寿命内单调递增，加载时按文件行序
 * 从 1 编起；内核走线 serial 与 UI 管道增删共用同一空间。
 *
 * 持久化：rules.tsv 行格式 = common 的 TAB 五段式（动作\t类别\t进程\t
 * 目标\t标志），加载经 rs_rules_parse 进 RS_RULE_TABLE（serial 不在文件
 * 里——common 行格式无此段），另起平行数组记 serial：RS_RULE_TABLE
 * 次序与 serials[] 次序恒一致（同索引对照），增删同步维护。
 *
 * 变更即同步（issue 明定 v1 全量同步，简单正确）：每次增/删/清/弹框落
 * 规则 → 重写 rules.tsv 全量 + 内核 RULES_CLEAR 后分批 RULES_SET
 * （批 ≤ RS_WIRE_RULES_MAX）。写文件是整表重写而非追加——重写保证文件
 * 与内存表逐字一致（追加式在删除语义下要靠标记行，v1 不引复杂度；
 * 4096 条上限的重写成本微不足道）。
 *
 * 线程安全：UI 连接线程（增删清）、驱动管理线程（弹框落规则 + 连接
 * 后首同步）都可能进本模块——全部表操作走内部临界区；同步与持久化在
 * 临界区外做（快照先行），避免持锁走 IO 把弹框分发线程钉在磁盘上。
 */

#include <stdio.h>
#include <string.h>
#include <wchar.h> /* wcscpy_s 的文档头是 wchar.h——显式包含，不依赖传递链 */

#include "RsSvc.h"

static RS_RULE_TABLE    gTable;
static RS_U64           gSerials[RS_RULE_MAX];
static RS_U64           gNextSerial = 1;
static CRITICAL_SECTION gRulesLock;
static CRITICAL_SECTION gSyncLock;  /* 全量同步序列互斥：CLEAR+SET 多步
                                     * 序列不可与另一同步交错（交错则
                                     * 内核终态取决于时序而非表态） */
static int              gRulesInit  = 0;

/* ------------------------------------------------------------------ */
/* 持久化：整表序列化（rs_rules_serialize）写 rules.tsv。失败返回 0。      */
/* 表空时文件写成空文件（无规则是合法状态）。                             */
/* ------------------------------------------------------------------ */
static int
SvcRulesSaveLocked(void)
{
    RS_U32 need;
    char  *buf = NULL;
    FILE  *fp  = NULL;
    int    ok  = 0;

    need = rs_rules_serialize(&gTable, NULL, 0);
    buf = (char *)HeapAlloc(GetProcessHeap(), 0, need + 1);
    if (buf == NULL) {
        return 0;
    }
    if (need > 0) {
        if (rs_rules_serialize(&gTable, buf, need + 1) == 0) {
            HeapFree(GetProcessHeap(), 0, buf);
            return 0;
        }
    } else {
        buf[0] = '\0';
    }

    /* rules.tsv 路径是宽串——转窄串喂 fopen 会丢非 ASCII；用 _wfopen
     * 直开宽路径（MSVC/mingw 都有）。 */
    fp = _wfopen(gRulesPath, L"wb");
    if (fp != NULL) {
        if (need == 0 || fwrite(buf, 1, need, fp) == need) {
            ok = 1;
        }
        fclose(fp);
    }

    HeapFree(GetProcessHeap(), 0, buf);
    return ok;
}

/* ------------------------------------------------------------------ */
/* 启动加载：读整个文件进内存 + rs_rules_parse。文件不存在/空 = 零规则      */
/* 合法初态（首装）。解析失败行按 common 语义中断——已入表的不回滚          */
/* （与 rs_rules_parse 一致，半文件状态记日志成文）。                      */
/* ------------------------------------------------------------------ */
static void
SvcRulesLoadFile(void)
{
    FILE   *fp;
    long    size;
    char   *buf = NULL;
    size_t  got;
    RS_U32  i;

    fp = _wfopen(gRulesPath, L"rb");
    if (fp == NULL) {
        return; /* 首装无文件：零规则初态 */
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return;
    }
    size = ftell(fp);
    if (size < 0 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return;
    }
    buf = (char *)HeapAlloc(GetProcessHeap(), 0, (size_t)size + 1);
    if (buf == NULL) {
        fclose(fp);
        return;
    }
    got = fread(buf, 1, (size_t)size, fp);
    fclose(fp);
    buf[got] = '\0';

    if (got > 0 && !rs_rules_parse(&gTable, buf)) {
        /* 半文件入表：病态行之后的规则丢失——记日志，不静默 */
        SvcLogEvent("svc rules file parse stopped mid-file (loaded %u rules)",
                    (unsigned int)gTable.count);
    }
    HeapFree(GetProcessHeap(), 0, buf);

    /* 加载序号：按文件行序从 1 编起 */
    for (i = 0; i < gTable.count; i++) {
        gSerials[i] = gNextSerial++;
    }
}

/* ------------------------------------------------------------------ */
/* 内核全量同步：CLEAR + 分批 SET（gSyncLock 互斥——多步序列不可交错，      */
/* 见 gSyncLock 注）。表在同步期间可能再变：每批构建时重进 gRulesLock        */
/* 重读活表，最差结果是漏发/多发同步中途的变更条目——而每次变更自带一轮        */
/* 尾部全量同步（变更路径必经 SvcRulesAfterChange），串行化保证最后一轮        */
/* 同步是完整终态：语义收敛。                                              */
/* ------------------------------------------------------------------ */
int
SvcRulesSyncToKernel(void)
{
    RS_WIRE_RULE batch[RS_WIRE_RULES_MAX];
    RS_U32       count;
    RS_U32       i;
    RS_U32       n;
    int          ok = 1;

    if (!SvcDriverConnected()) {
        return 0; /* 未连接：跳过，连接成功后的首同步会补（不算错误） */
    }

    EnterCriticalSection(&gSyncLock);

    EnterCriticalSection(&gRulesLock);
    count = gTable.count;
    LeaveCriticalSection(&gRulesLock);

    /* CLEAR（请求体只有消息类型） */
    {
        RS_U32 mt = RS_MSG_RULES_CLEAR;

        if (!SvcDriverSend(&mt, sizeof(mt), NULL, 0, NULL)) {
            LeaveCriticalSection(&gSyncLock);
            return 0;
        }
    }

    /* 分批 SET：逐条从活表重读（每批构建时重进临界区）——快照与发送
     * 之间表可能变，最差结果是多发/少发快照后变更的条目，而变更本身
     * 必触发新一轮全量同步收口：v1 语义闭合 */
    for (i = 0; i < count; i += RS_WIRE_RULES_MAX) {
        RS_U8  wireBuf[sizeof(RS_U32) + sizeof(batch)];
        RS_U32 batchCount;
        RS_U32 j;

        EnterCriticalSection(&gRulesLock);
        n = gTable.count;
        batchCount = 0;
        for (j = 0; j < RS_WIRE_RULES_MAX && i + j < count && i + j < n; j++) {
            RS_RULE *r = &gTable.rules[i + j];

            memset(&batch[j], 0, sizeof(batch[j]));
            batch[j].action = r->action;
            batch[j].kind   = r->kind;
            batch[j].flags  = r->flags;
            batch[j].serial = gSerials[i + j];
            memcpy(batch[j].process, r->process, sizeof(batch[j].process));
            memcpy(batch[j].target,  r->target,  sizeof(batch[j].target));
            batchCount++;
        }
        LeaveCriticalSection(&gRulesLock);

        if (batchCount == 0) {
            break; /* 表缩短了：本轮同步到此为止，变更轮的同步会补全 */
        }

        /* 走线布局：msgType（RS_U32）+ RS_WIRE_RULE[n]——内核按
         * InLen - sizeof(RS_U32) 模 sizeof(RS_WIRE_RULE) == 0 校验整段
         * （KComm.c）。x64 允许未对齐读，两侧同构消费同一布局。 */
        {
            RS_U32 mt = RS_MSG_RULES_SET;
            memcpy(wireBuf, &mt, sizeof(mt));
        }
        memcpy(wireBuf + sizeof(RS_U32), batch, batchCount * sizeof(RS_WIRE_RULE));

        if (!SvcDriverSend(wireBuf,
                           sizeof(RS_U32) + batchCount * (DWORD)sizeof(RS_WIRE_RULE),
                           NULL, 0, NULL)) {
            ok = 0;
            break;
        }
    }
    LeaveCriticalSection(&gSyncLock);
    return ok;
}

int
SvcRulesInit(void)
{
    InitializeCriticalSection(&gRulesLock);
    InitializeCriticalSection(&gSyncLock);
    rs_rules_init(&gTable);
    memset(gSerials, 0, sizeof(gSerials));
    gNextSerial = 1;
    gRulesInit  = 1;

    EnterCriticalSection(&gRulesLock);
    SvcRulesLoadFile();
    LeaveCriticalSection(&gRulesLock);

    if (gTable.count > 0) {
        SvcLogEvent("svc rules loaded count=%u", (unsigned int)gTable.count);
    }
    return 1;
}

void
SvcRulesUninit(void)
{
    if (!gRulesInit) {
        return;
    }
    gRulesInit = 0;
    DeleteCriticalSection(&gRulesLock);
    DeleteCriticalSection(&gSyncLock);
}

/* 变更后流程：持久化 + 日志 + 同步（临界区外）。 */
static void
SvcRulesAfterChange(const char *what)
{
    EnterCriticalSection(&gRulesLock);
    if (!SvcRulesSaveLocked()) {
        SvcLogEvent("svc rules save failed (%s)", what);
    }
    LeaveCriticalSection(&gRulesLock);

    SvcLogEvent("svc rules changed (%s) count=%u", what,
                (unsigned int)SvcRulesCount());

    if (!SvcRulesSyncToKernel() && SvcDriverConnected()) {
        SvcLogEvent("svc rules kernel sync failed (%s)", what);
    }
}

int
SvcRulesAddRule(RS_U32 action, RS_U32 kind,
                const WCHAR *process, const WCHAR *target, RS_U32 flags,
                RS_U64 *outSerial)
{
    int    ok;
    RS_U64 serial = 0;

    if (process == NULL || target == NULL) {
        return 0;
    }
    if (action != RS_ACTION_ALLOW && action != RS_ACTION_BLOCK &&
        action != RS_ACTION_ASK) {
        return 0;
    }
    if (kind != RS_KIND_FILE && kind != RS_KIND_NET) {
        return 0;
    }

    EnterCriticalSection(&gRulesLock);
    ok = rs_rules_add(&gTable, action, kind,
                      (const RS_WCHAR *)process, (const RS_WCHAR *)target, flags);
    if (ok) {
        serial = gNextSerial++;
        gSerials[gTable.count - 1] = serial;
    }
    LeaveCriticalSection(&gRulesLock);

    if (!ok) {
        return 0;
    }
    if (outSerial != NULL) {
        *outSerial = serial;
    }
    SvcRulesAfterChange("add");
    return 1;
}

/* ------------------------------------------------------------------ */
/* net 目标解析展开（issue #39）：域名形目标经 SvcDnsResolveExpand 逐    */
/* 地址落等价 ip:port 规则；IP 字面量形直落入表。                        */
/*                                                                      */
/* 词形判别走 common 的 rs_nettarget_classify（唯一权威）。返回语义：    */
/*   1 = 至少一条规则落表；                                              */
/*   0 = 病态/失败——调用方按此如实报错，不落静默空规则。                  */
/* 多地址展开的中途失败（表满等）按已落部分留存 + 上行失败处理：          */
/* 半展开状态好过「以为全控其实零控」——用户看到错误知道要重试，           */
/* 而已落的规则本身是有效管控（语义收敛方向：宁可见部分+报错，            */
/* 不可静默全丢）。                                                      */
/* ------------------------------------------------------------------ */

/* 展开回调上下文：把解析出的每条 ip:port 串落进规则表 */
/* 展开回调上下文：把解析出的每条 ip:port 串落进规则表 */
typedef struct RS_DNS_LAND_CTX {
    RS_U32       action;
    const WCHAR *process;
    RS_U32       flags;
    int          landed;   /* 已落条数 */
    int          failed;   /* 落表失败发生位 */
} RS_DNS_LAND_CTX;

static int
SvcRulesLandOneTarget(const WCHAR *targetWide, void *ctxRaw)
{
    RS_DNS_LAND_CTX *ctx = (RS_DNS_LAND_CTX *)ctxRaw;

    /* 展开面忠实递出（含 DNS 答案内的重复地址——重复规则同义互换、
     * 匹配结果不变，去重是表管理语义不是解析语义，不在本面做） */
    if (!SvcRulesAddRule(ctx->action, RS_KIND_NET, ctx->process,
                         targetWide, ctx->flags, NULL)) {
        ctx->failed = 1;
        return 0; /* 中断展开（表满等）——已落部分留存，失败上行 */
    }
    ctx->landed++;
    return 1;
}

int
SvcRulesNetAddTarget(RS_U32 action, const WCHAR *process,
                     const WCHAR *target, RS_U32 flags)
{
    RS_NETTARGET shape;
    RS_WCHAR     hostWide[RS_TARGET_MAX];
    size_t       i;

    if (process == NULL || target == NULL) {
        return 0;
    }

    /* 非精确形（prefix/wildcard）目标不走解析面：通配 "*" 与前缀串
     * 都不是 DNS 词——直落入表（wildcard "*" 是 *ALL 决策的落地形，
     * 契约内合法） */
    if (flags != 0) {
        return SvcRulesAddRule(action, RS_KIND_NET, process, target, flags, NULL);
    }

    if (!rs_nettarget_classify_w((const RS_WCHAR *)target, &shape)) {
        /* 畸形目标（空口/超域/字符域外）：如实失败——不落静默空规则 */
        SvcLogEvent("svc net target malformed, rule rejected");
        return 0;
    }

    if (shape.kind == RS_NETTARGET_IPV4 || shape.kind == RS_NETTARGET_IPV6) {
        /* IP 字面量形：内核目标串同族——直落入表，无需解析 */
        return SvcRulesAddRule(action, RS_KIND_NET, process, target, flags, NULL);
    }

    /* 域名形：剥口取主机段，解析展开逐地址落规则 */
    if (shape.hostLen == 0 || shape.hostLen >= RS_TARGET_MAX) {
        return 0;
    }
    for (i = 0; i < shape.hostLen; i++) {
        hostWide[i] = ((const RS_WCHAR *)target)[i];
    }
    hostWide[shape.hostLen] = 0;

    {
        RS_DNS_LAND_CTX ctx;

        memset(&ctx, 0, sizeof(ctx));
        ctx.action  = action;
        ctx.process = process;
        ctx.flags   = flags;

        if (!SvcDnsResolveExpand((const WCHAR *)hostWide,
                                 shape.port, (int)shape.hasPort,
                                 SvcRulesLandOneTarget, &ctx)) {
            /* 解析失败/零结果/中途落表失败：如实上行（已落部分留存——
             * 见函数头注语义）；全程无静默空规则 */
            SvcLogEvent("svc net domain resolution/expansion failed "
                        "(landed=%d failed=%d)", ctx.landed, ctx.failed);
            return 0;
        }
        SvcLogEvent("svc net domain expanded: %d address rule(s) landed",
                    ctx.landed);
        return ctx.landed > 0 ? 1 : 0;
    }
}

int
SvcRulesDeleteBySerial(RS_U64 serial)
{
    RS_U32 i;
    RS_U32 idx = RS_RULE_MAX;
    int    found = 0;

    EnterCriticalSection(&gRulesLock);
    for (i = 0; i < gTable.count; i++) {
        if (gSerials[i] == serial) {
            idx = i;
            found = 1;
            break;
        }
    }
    if (found) {
        /* rs_rules_del 前移表内后续规则；serials 平行数组同步前移 */
        if (rs_rules_del(&gTable, idx)) {
            memmove(&gSerials[idx], &gSerials[idx + 1],
                    (gTable.count - idx) * sizeof(RS_U64));
        } else {
            found = 0;
        }
    }
    LeaveCriticalSection(&gRulesLock);

    if (!found) {
        return 0;
    }
    SvcRulesAfterChange("del");
    return 1;
}

int
SvcRulesClearAll(void)
{
    EnterCriticalSection(&gRulesLock);
    rs_rules_init(&gTable);
    memset(gSerials, 0, sizeof(gSerials));
    LeaveCriticalSection(&gRulesLock);

    SvcRulesAfterChange("clear");
    return 1;
}

int
SvcRulesLandDecision(RS_U32 decision, RS_U32 kind,
                     const WCHAR *process, const WCHAR *target)
{
    RS_U32 action;
    RS_U32 flags;
    WCHAR  ruleTarget[RS_TARGET_MAX];

    switch (decision) {
    case RS_DEC_ALLOW_ALL:
        action = RS_ACTION_ALLOW;
        flags  = RS_RULE_WILDCARD;
        break;
    case RS_DEC_BLOCK_ALL:
        action = RS_ACTION_BLOCK;
        flags  = RS_RULE_WILDCARD;
        break;
    case RS_DEC_ALLOW_TARGET:
        action = RS_ACTION_ALLOW;
        flags  = 0;
        break;
    case RS_DEC_BLOCK_TARGET:
        action = RS_ACTION_BLOCK;
        flags  = 0;
        break;
    default:
        return 0; /* *_ONCE 不落规则 */
    }

    /* *ALL → 目标恒 "*"（与内核 KRuleFromDecision 翻译语义逐字一致：
     * WILDCARD 标志 + 目标 "*" 两者齐备才通配）；*TARGET → 双精确 */
    if (flags == RS_RULE_WILDCARD) {
        ruleTarget[0] = L'*';
        ruleTarget[1] = L'\0';
        return SvcRulesAddRule(action, kind, process, ruleTarget, flags, NULL);
    }

    if (wcscpy_s(ruleTarget, RS_TARGET_MAX, target) != 0) {
        return 0;
    }

    /* net 类 *TARGET 决策落地走解析展开面（issue #39）：弹框递进来的
     * 目标串是内核拼的 ip:port 字面量（词形面判 IPV4/IPV6），直落入表；
     * 域名形在弹框路径理论不可达（内核不产域名串——本函数的域名支是
     * 防御性覆盖，与 UI 管道入表面共用同一展开语义） */
    if (kind == RS_KIND_NET) {
        return SvcRulesNetAddTarget(action, process, ruleTarget, flags);
    }
    return SvcRulesAddRule(action, kind, process, ruleTarget, flags, NULL);
}

RS_U32
SvcRulesSnapshot(RS_RULE *out, RS_U64 *serials, RS_U32 maxCount)
{
    RS_U32 count;
    RS_U32 n;

    EnterCriticalSection(&gRulesLock);
    count = gTable.count;
    if (out != NULL && maxCount > 0) {
        n = count < maxCount ? count : maxCount;
        memcpy(out, gTable.rules, n * sizeof(RS_RULE));
        if (serials != NULL) {
            memcpy(serials, gSerials, n * sizeof(RS_U64));
        }
    }
    LeaveCriticalSection(&gRulesLock);
    return count;
}

RS_U32
SvcRulesCount(void)
{
    RS_U32 count;

    EnterCriticalSection(&gRulesLock);
    count = gTable.count;
    LeaveCriticalSection(&gRulesLock);
    return count;
}
