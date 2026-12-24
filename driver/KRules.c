/*
 * KRules.c — 内核规则表：链表 + KSPIN_LOCK。
 *
 * 匹配语义与 common/RsRules.c 逐字一致（tests/test_match.c 是活文档）：
 *   - 进程匹配恒为整串、忽略大小写；
 *   - 目标默认整串忽略大小写；RS_RULE_PREFIX 前缀匹配；RS_RULE_WILDCARD
 *     且目标为 "*" 时通配该类别一切；
 *   - 表内次序即优先级，首条命中即返回其动作；无命中返回 -1；上限 4096 条。
 *
 * 实现取舍：common 侧是定长数组、按下标删除；内核侧按 issue #2 是链表、
 * 按 serial 删除（serial 由服务侧分配，内核不校验唯一性——服务是序号
 * 唯一权威，重复 serial 入表时 Remove 命中先入者）。次序语义两侧一致：
 * 追加到表尾、命中即返回，链表序 = 数组序。
 *
 * 内存（issue #2 成文）：ExAllocatePool2(POOL_FLAG_NON_PAGED, …, RS_TAG)；
 * 字符串按 UNICODE_STRING 缓冲自分配——节点一次分配、进程串一次、目标
 * 串一次，共三笔；任一笔失败回滚已分配的笔（错误分支完整清理）。
 * 上限 RS_RULE_MAX（4096）防无界增长。
 *
 * 忽略大小写：RtlUpcaseUnicodeString 语义 = common 的 towlower（issue
 * 原话）。比较时对两串各做大写折叠副本比较一次——折叠是临时缓冲，
 * 比较完即释；单字符 RtlUpcaseUnicodeChar 与同向整串折叠逐字等价
 * （ASCII 域内与 common 的 rs_wlower 逐字一致；Unicode 域 Rtl 是全
 * 折叠、common 只折叠 ASCII——匹配输入的路径/进程名/IPv4 串在 ASCII
 * 域内时两侧逐字一致，非 ASCII 域内核侧折叠更宽，安全方向收敛于
 * 「更可能命中」——命中后动作是规则持有者的意图，无放行放大）。
 */

#include "RingSeal.h"

typedef struct KRULE_NODE {
    LIST_ENTRY     link;
    RS_U64         serial;
    RS_U32         action;
    RS_U32         kind;
    RS_U32         flags;
    UNICODE_STRING process;   /* Buffer 自分配，NUL 终止在分配内 */
    UNICODE_STRING target;    /* 同上 */
} KRULE_NODE;

static LIST_ENTRY gRuleList;
static KSPIN_LOCK gRuleLock;
static ULONG      gRuleCount;

void
KRulesInit (
    void
    )
{
    InitializeListHead(&gRuleList);
    KeInitializeSpinLock(&gRuleLock);
    gRuleCount = 0;
}

static ULONG
KRuleCchLen (
    _In_ PCWSTR s
    )
{
    ULONG n = 0;

    while (s[n] != L'\0') {
        n++;
    }
    return n;
}

/* 分配并拷入一个 NUL 终止宽串的 UNICODE_STRING 复本；
 * 失败返回 FALSE（us 保持零态，无需清理） */
static BOOLEAN
KRuleDupStr (
    _Out_ PUNICODE_STRING us,
    _In_ PCWSTR src,
    _In_ ULONG srcCch
    )
{
    ULONG bytes = (srcCch + 1) * sizeof(WCHAR);

    us->Buffer = (PWSTR)ExAllocatePool2(POOL_FLAG_NON_PAGED, bytes, RS_TAG);
    if (us->Buffer == NULL) {
        us->Length        = 0;
        us->MaximumLength = 0;
        return FALSE;
    }
    RtlCopyMemory(us->Buffer, src, srcCch * sizeof(WCHAR));
    us->Buffer[srcCch] = L'\0';
    us->Length         = (USHORT)(srcCch * sizeof(WCHAR));
    us->MaximumLength  = (USHORT)bytes;
    return TRUE;
}

static void
KRuleFreeNode (
    _In_ KRULE_NODE *node
    )
{
    if (node->process.Buffer != NULL) {
        ExFreePoolWithTag(node->process.Buffer, RS_TAG);
        node->process.Buffer = NULL;
    }
    if (node->target.Buffer != NULL) {
        ExFreePoolWithTag(node->target.Buffer, RS_TAG);
        node->target.Buffer = NULL;
    }
    ExFreePoolWithTag(node, RS_TAG);
}

/* 忽略大小写整串相等（NUL 终止双串；与 common rs_weq 逐字同语义）。
 * RtlUpcaseUnicodeChar 单字符折叠 = RtlUpcaseUnicodeString 的逐字符
 * 构成，同向折叠后比较。 */
static BOOLEAN
KRuleEq (
    _In_ PCWSTR a,
    _In_ PCWSTR b
    )
{
    ULONG i = 0;

    for (;;) {
        WCHAR ca = (WCHAR)RtlUpcaseUnicodeChar(a[i]);
        WCHAR cb = (WCHAR)RtlUpcaseUnicodeChar(b[i]);

        if (ca != cb) {
            return FALSE;
        }
        if (ca == L'\0') {
            return TRUE;
        }
        i++;
    }
}

/* b 是否为 a 的前缀（忽略大小写，逐字符比到 b 结束；
 * 与 common rs_wprefix 逐字同语义） */
static BOOLEAN
KRulePrefix (
    _In_ PCWSTR a,
    _In_ PCWSTR b
    )
{
    ULONG i = 0;

    while (b[i] != L'\0') {
        if (a[i] == L'\0') {
            return FALSE;
        }
        if ((WCHAR)RtlUpcaseUnicodeChar(a[i]) != (WCHAR)RtlUpcaseUnicodeChar(b[i])) {
            return FALSE;
        }
        i++;
    }
    return TRUE;
}

BOOLEAN
KRulesAdd (
    _In_ RS_U64 serial,
    _In_ RS_U32 action,
    _In_ RS_U32 kind,
    _In_ PCWSTR process,
    _In_ PCWSTR target,
    _In_ RS_U32 flags
    )
{
    KRULE_NODE *node = NULL;
    ULONG       plen;
    ULONG       tlen;
    KIRQL       irql;
    BOOLEAN     processOk = FALSE;
    BOOLEAN     targetOk  = FALSE;

    if (process == NULL || target == NULL) {
        return FALSE;
    }
    plen = KRuleCchLen(process);
    tlen = KRuleCchLen(target);
    /* 与 common rs_rules_add 同校验域：空串/超容量/非法 flags 拒入 */
    if (plen == 0 || plen >= RS_PROCESS_MAX || tlen == 0 || tlen >= RS_TARGET_MAX) {
        return FALSE;
    }
    if (flags != 0 && flags != RS_RULE_PREFIX && flags != RS_RULE_WILDCARD) {
        return FALSE;
    }

    node = (KRULE_NODE *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                         sizeof(KRULE_NODE),
                                         RS_TAG);
    if (node == NULL) {
        return FALSE;
    }
    RtlZeroMemory(node, sizeof(KRULE_NODE));

    /* 三笔分配（节点/进程串/目标串），失败逐笔回滚 */
    processOk = KRuleDupStr(&node->process, process, plen);
    if (!processOk) {
        ExFreePoolWithTag(node, RS_TAG);
        return FALSE;
    }
    targetOk = KRuleDupStr(&node->target, target, tlen);
    if (!targetOk) {
        ExFreePoolWithTag(node->process.Buffer, RS_TAG);
        ExFreePoolWithTag(node, RS_TAG);
        return FALSE;
    }

    node->serial = serial;
    node->action = action;
    node->kind   = kind;
    node->flags  = flags;

    KeAcquireSpinLock(&gRuleLock, &irql);
    if (gRuleCount >= RS_RULE_MAX) {
        KeReleaseSpinLock(&gRuleLock, irql);
        KRuleFreeNode(node);
        return FALSE;
    }
    /* 追加到表尾：表内次序即优先级 */
    InsertTailList(&gRuleList, &node->link);
    gRuleCount++;
    KeReleaseSpinLock(&gRuleLock, irql);

    return TRUE;
}

BOOLEAN
KRulesRemove (
    _In_ RS_U64 serial
    )
{
    KIRQL       irql;
    LIST_ENTRY *entry;
    KRULE_NODE *victim = NULL;

    KeAcquireSpinLock(&gRuleLock, &irql);
    for (entry = gRuleList.Flink; entry != &gRuleList; entry = entry->Flink) {
        KRULE_NODE *node = CONTAINING_RECORD(entry, KRULE_NODE, link);

        if (node->serial == serial) {
            victim = node;
            RemoveEntryList(&node->link);
            gRuleCount--;
            break;
        }
    }
    KeReleaseSpinLock(&gRuleLock, irql);

    if (victim == NULL) {
        return FALSE;
    }
    /* 释放出锁进行：缩短临界区，ExFreePoolWithTag 在 DISPATCH 也合法 */
    KRuleFreeNode(victim);
    return TRUE;
}

void
KRulesClear (
    void
    )
{
    KIRQL       irql;
    LIST_ENTRY  detached;
    LIST_ENTRY *entry;

    /* 整链摘出后出锁逐节点释放：临界区 O(1)，释放成本不平摊给
     * 其他核的规则匹配 */
    InitializeListHead(&detached);

    KeAcquireSpinLock(&gRuleLock, &irql);
    while (!IsListEmpty(&gRuleList)) {
        entry = RemoveHeadList(&gRuleList);
        InsertTailList(&detached, entry);
    }
    gRuleCount = 0;
    KeReleaseSpinLock(&gRuleLock, irql);

    while (!IsListEmpty(&detached)) {
        entry = RemoveHeadList(&detached);
        KRuleFreeNode(CONTAINING_RECORD(entry, KRULE_NODE, link));
    }
}

ULONG
KRulesCount (
    void
    )
{
    KIRQL irql;
    ULONG count;

    KeAcquireSpinLock(&gRuleLock, &irql);
    count = gRuleCount;
    KeReleaseSpinLock(&gRuleLock, irql);

    return count;
}

void
KRulesUninit (
    void
    )
{
    KRulesClear();
}

/* UNICODE_STRING → 逐字符访问的临时视图：Length 不计 NUL，
 * 但 Buffer 有 NUL 终止（KRuleDupStr 保证）——直接当 C 串读合法 */
LONG
KRulesMatch (
    _In_ RS_U32 kind,
    _In_ PCWSTR process,
    _In_ PCWSTR target
    )
{
    KIRQL       irql;
    LIST_ENTRY *entry;
    LONG        result = -1;

    if (process == NULL || target == NULL) {
        return -1;
    }

    KeAcquireSpinLock(&gRuleLock, &irql);
    for (entry = gRuleList.Flink; entry != &gRuleList; entry = entry->Flink) {
        KRULE_NODE *node = CONTAINING_RECORD(entry, KRULE_NODE, link);
        BOOLEAN     targetHit;

        /* kind 隔离（与 common rs_rules_match 同序：先类别后进程再目标） */
        if (node->kind != kind) {
            continue;
        }
        if (!KRuleEq(node->process.Buffer, process)) {
            continue;
        }
        if ((node->flags & RS_RULE_WILDCARD) != 0 &&
            node->target.Buffer[0] == L'*' && node->target.Buffer[1] == L'\0') {
            targetHit = TRUE;
        } else if ((node->flags & RS_RULE_PREFIX) != 0) {
            targetHit = KRulePrefix(target, node->target.Buffer);
        } else {
            targetHit = KRuleEq(node->target.Buffer, target);
        }
        if (targetHit) {
            result = (LONG)node->action;
            break;
        }
    }
    KeReleaseSpinLock(&gRuleLock, irql);

    return result;
}

BOOLEAN
KRuleFromDecision (
    _In_ RS_U32 decision,
    _In_ RS_U32 kind,
    _In_ PCWSTR process,
    _In_ PCWSTR target,
    _Out_ RS_U32 *action,
    _Out_ RS_U32 *flags,
    _Out_writes_(RS_PROCESS_MAX) PWSTR outProcess,
    _Out_writes_(RS_TARGET_MAX) PWSTR outTarget
    )
{
    ULONG plen;
    ULONG tlen;

    UNREFERENCED_PARAMETER(kind); /* kind 由调用方入表时自带，翻译只翻动作与目标形 */

    if (process == NULL || target == NULL || action == NULL || flags == NULL ||
        outProcess == NULL || outTarget == NULL) {
        return FALSE;
    }

    switch (decision) {
    case RS_DEC_ALLOW_ALL:
        *action = RS_ACTION_ALLOW;
        *flags  = RS_RULE_WILDCARD;
        break;
    case RS_DEC_BLOCK_ALL:
        *action = RS_ACTION_BLOCK;
        *flags  = RS_RULE_WILDCARD;
        break;
    case RS_DEC_ALLOW_TARGET:
        *action = RS_ACTION_ALLOW;
        *flags  = 0;
        break;
    case RS_DEC_BLOCK_TARGET:
        *action = RS_ACTION_BLOCK;
        *flags  = 0;
        break;
    case RS_DEC_ALLOW_ONCE:
    case RS_DEC_BLOCK_ONCE:
    default:
        /* *_ONCE 不落规则；未知决策同样不落（安全方向：不落规则
         * 最坏是下次再问，错落规则是静默放行/错杀） */
        return FALSE;
    }

    plen = KRuleCchLen(process);
    if (plen == 0 || plen >= RS_PROCESS_MAX) {
        return FALSE;
    }
    RtlCopyMemory(outProcess, process, (plen + 1) * sizeof(WCHAR));

    if (*flags == RS_RULE_WILDCARD) {
        /* 通配规则的目标恒为 "*"（与 common 的通配语义条件一致：
         * WILDCARD 标志 + 目标 "*" 两者齐备才通配） */
        outTarget[0] = L'*';
        outTarget[1] = L'\0';
    } else {
        tlen = KRuleCchLen(target);
        if (tlen == 0 || tlen >= RS_TARGET_MAX) {
            return FALSE;
        }
        RtlCopyMemory(outTarget, target, (tlen + 1) * sizeof(WCHAR));
    }

    return TRUE;
}
