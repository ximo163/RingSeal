/*
 * KProcess.c — 进程映像路径表 + 系统旁路名单 + 发起链（issue #27）。
 *
 * PsSetCreateProcessNotifyRoutineEx 回调在进程创建时抄录映像全路径
 * （回调的 Info->ImageFileName），退出时摘除。表 + KSPIN_LOCK；
 * 查询接口把路径拷进调用方缓冲（拷贝在锁内完成，出锁后调用方独占）。
 *
 * 发起链（issue #27）：创建回调同时抄录 Info->ParentProcessId，沿
 * 父 PID 在表内上溯祖先映像链，最多 RS_KCHAIN_MAX（4）层，更深截断
 * （不因截断失败）；父槽缺席/PID 复用导致的断链按「记到断点为止」
 * 成文——链是创建时刻的快照（拷贝不是引用），先祖此后退出不影响
 * 已抄录行。PID 复用可能造成假环（A 的父记成 B、B 的父记成 A），
 * 环在层数帽下必然终止，垃圾层级按病态输入接受。链面只做规则匹配
 * 与显示标注（后续阻断面消费），不参与归账——流量行按属主映像一
 * 映像一行（诚实原则，不折叠）。
 *
 * 容量取舍：固定槽位（非分页一次预分配，不随负载增长）；槽满时创建
 * 回调静默放弃抄录——该进程此后的访问按「映像路径未知」走空串匹配，
 * 无规则命中则问服务，安全方向收敛（宁问不漏）。内存面诚实账：
 * 每槽映像 1KB + 链 4KB，256 槽约 1.32MB 静态非分页——发起链是
 * issue #27 明令的槽位，代价成文（无动态面，最坏即此数）。
 *
 * 全部内存非分页、无 PAGE 段例程：创建/退出回调与查询都在任意 IRQL
 * 可达的路径上，自旋锁同步。
 */

#include "RingSeal.h"

#define KPROCESS_MAX_ENTRIES 256u

typedef struct KPROCESS_ENTRY {
    HANDLE  pid;                              /* NULL = 空槽 */
    HANDLE  parentPid;                        /* 创建时的父 PID（0=未知） */
    WCHAR   imagePath[RS_PROCESS_MAX];        /* NUL 终止的全路径 */
    WCHAR   chain[RS_KCHAIN_MAX][RS_PROCESS_MAX]; /* 发起链快照：
                                  * chain[0]=父、chain[1]=祖父…；未考
                                  * 层清零（链断在可考处） */
    ULONG   chainLen;                         /* 实考层数 ≤ RS_KCHAIN_MAX */
} KPROCESS_ENTRY;

static KPROCESS_ENTRY gProcessTable[KPROCESS_MAX_ENTRIES];
static KSPIN_LOCK     gProcessLock;
static BOOLEAN        gProcessNotifyRegistered = FALSE;

/* ------------------------------------------------------------------ */
/* 映像名比较辅助：取全路径最后一段（'\\' 或 '/' 之后），忽略大小写      */
/* 与名单项比较。名单项是纯映像名（csrss.exe 等）或进程名（System）。   */
/* ------------------------------------------------------------------ */
static PCWSTR
KProcessImageName (
    _In_ PCWSTR path
    )
{
    PCWSTR last = path;
    PCWSTR p;

    if (path == NULL) {
        return L"";
    }
    for (p = path; *p != L'\0'; p++) {
        if (*p == L'\\' || *p == L'/') {
            last = p + 1;
        }
    }
    return last;
}

/* 忽略大小写整串相等（ASCII 域折叠，与 common 语义一致：
 * RtlUpcaseUnicodeString 语义 = common 的 towlower 折叠方向相反
 * 但等价——两边同向折叠后比较）。内核侧用 RtlUpcaseUnicodeChar。 */
static BOOLEAN
KProcessNameEqual (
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

/* ------------------------------------------------------------------ */
/* 系统旁路名单：系统进程（System/csrss/wininit/services/smss/lsass/    */
/* svchost）与自家组件（RingSealSvc/RingSealPop）直接放行——不经过这些    */
/* 进程的访问管控，防自锁（服务自己拉规则同步时被自己拦下）与死锁         */
/* （弹框等待服务回执、服务等待弹框通信）。名单匹配映像名忽略大小写。     */
/* ------------------------------------------------------------------ */
static PCWSTR gBypassNames[] = {
    L"System",
    L"csrss.exe",
    L"wininit.exe",
    L"services.exe",
    L"smss.exe",
    L"lsass.exe",
    L"svchost.exe",
    L"RingSealSvc.exe",
    L"RingSealPop.exe",
};

BOOLEAN
RsIsSystemBypass (
    _In_ PCWSTR imagePath
    )
{
    PCWSTR name;
    ULONG  i;

    if (imagePath == NULL || imagePath[0] == L'\0') {
        return FALSE;
    }
    name = KProcessImageName(imagePath);
    for (i = 0; i < ARRAYSIZE(gBypassNames); i++) {
        if (KProcessNameEqual(name, gBypassNames[i])) {
            return TRUE;
        }
    }
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* 进程创建/退出通知回调                                                */
/* ------------------------------------------------------------------ */
static VOID
KProcessNotifyRoutine (
    _Inout_ PEPROCESS Process,
    _In_ HANDLE ProcessId,
    _Inout_opt_ PPS_CREATE_NOTIFY_INFO CreateInfo
    )
{
    KIRQL irql;

    UNREFERENCED_PARAMETER(Process);

    KeAcquireSpinLock(&gProcessLock, &irql);

    if (CreateInfo == NULL) {
        /* 进程退出：摘除对应槽位 */
        ULONG i;

        for (i = 0; i < KPROCESS_MAX_ENTRIES; i++) {
            if (gProcessTable[i].pid == ProcessId) {
                /* 槽位复用前清全字段——发起链三件套（parentPid/chain/
                 * chainLen）一并清零：不清则后入住客读到前住客的旧链
                 * （PID 复用 + 槽位复用叠加即错链归错人） */
                gProcessTable[i].pid = NULL;
                gProcessTable[i].parentPid = NULL;
                gProcessTable[i].imagePath[0] = L'\0';
                RtlZeroMemory(gProcessTable[i].chain,
                              sizeof(gProcessTable[i].chain));
                gProcessTable[i].chainLen = 0;
                break;
            }
        }
    } else {
        /* 进程创建：抄录映像全路径。ImageFileName 可能为 NULL
         * （系统内核态进程）或串长超容量——两者都按空串入表，
         * 表语义是「已见该 PID 但路径未知」，查询返回 FALSE。 */
        ULONG i;
        ULONG slot = KPROCESS_MAX_ENTRIES;

        for (i = 0; i < KPROCESS_MAX_ENTRIES; i++) {
            if (gProcessTable[i].pid == NULL) {
                slot = i;
                break;
            }
        }
        if (slot < KPROCESS_MAX_ENTRIES) {
            gProcessTable[slot].pid = ProcessId;
            gProcessTable[slot].imagePath[0] = L'\0';
            gProcessTable[slot].chainLen = 0;
            RtlZeroMemory(gProcessTable[slot].chain,
                          sizeof(gProcessTable[slot].chain));
            gProcessTable[slot].parentPid = NULL;

            if (CreateInfo->ImageFileName != NULL) {
                ULONG srcChars = CreateInfo->ImageFileName->Length / sizeof(WCHAR);

                /* 超长截断到容量内（含 NUL 必须装下；装不下的部分
                 * 直接截尾——映像全路径超长是病态输入，宁截不崩） */
                if (srcChars >= RS_PROCESS_MAX) {
                    srcChars = RS_PROCESS_MAX - 1;
                }
                RtlCopyMemory(gProcessTable[slot].imagePath,
                              CreateInfo->ImageFileName->Buffer,
                              srcChars * sizeof(WCHAR));
                gProcessTable[slot].imagePath[srcChars] = L'\0';
            }

            /* 发起链（issue #27）：抄录父 PID 并沿父 PID 在表内上溯，
             * 最多 RS_KCHAIN_MAX 层。断链（父槽缺席/PID 复用指向已退
             * 出者）按「记到断点为止」成文；链是创建时刻的快照拷贝，
             * 先祖此后退出不影响已抄录行。环在层数帽下必然终止——
             * PID 复用假环的垃圾层级按病态输入接受（文件头注）。 */
            gProcessTable[slot].parentPid = CreateInfo->ParentProcessId;
            {
                HANDLE cur = CreateInfo->ParentProcessId;
                ULONG  depth = 0;
                ULONG  guard = 0;   /* 全表遍历次数上界：每深一层至多
                                     * 扫一遍全表，4 层至多 4 遍——
                                     * 防任何逻辑病态下的死循环 */

                while (cur != NULL && depth < RS_KCHAIN_MAX &&
                       guard < RS_KCHAIN_MAX) {
                    BOOLEAN advanced = FALSE;

                    guard++;
                    for (i = 0; i < KPROCESS_MAX_ENTRIES; i++) {
                        if (gProcessTable[i].pid == cur) {
                            ULONG srcChars = 0;

                            /* 扫描定界在槽容量内（与 KProcessLookup 同
                             * 防御——抄录路径保证 NUL 终止但查询面不
                             * 盲信） */
                            while (srcChars < RS_PROCESS_MAX &&
                                   gProcessTable[i].imagePath[srcChars] != L'\0') {
                                srcChars++;
                            }
                            if (srcChars > 0) {
                                RtlCopyMemory(gProcessTable[slot].chain[depth],
                                              gProcessTable[i].imagePath,
                                              (srcChars + 1) * sizeof(WCHAR));
                                depth++;
                                cur = gProcessTable[i].parentPid;
                                advanced = TRUE;
                            }
                            /* srcChars == 0：该层映像路径不可考（空串
                             * 系统进程槽）——链断于此，不把空串层计入
                             * chainLen（记到断点为止；advanced 保持
                             * FALSE，下方统一断链出口） */
                            break;
                        }
                    }
                    if (!advanced) {
                        break;   /* 父槽缺席/映像不可考：断链即终 */
                    }
                }
                gProcessTable[slot].chainLen = depth;
            }
        }
        /* 槽满：静默放弃（见文件头注的取舍说明） */
    }

    KeReleaseSpinLock(&gProcessLock, irql);
}

NTSTATUS
KProcessInit (
    void
    )
{
    NTSTATUS status;

    KeInitializeSpinLock(&gProcessLock);
    RtlZeroMemory(gProcessTable, sizeof(gProcessTable));

    status = PsSetCreateProcessNotifyRoutineEx(KProcessNotifyRoutine, FALSE);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    gProcessNotifyRegistered = TRUE;
    return STATUS_SUCCESS;
}

void
KProcessUninit (
    void
    )
{
    if (gProcessNotifyRegistered) {
        /* 解注册失败（理论上只在未注册时发生）无清理可做——
         * 驱动卸载路径上不放弃其余清理，幂等语义见头注。 */
        (void)PsSetCreateProcessNotifyRoutineEx(KProcessNotifyRoutine, TRUE);
        gProcessNotifyRegistered = FALSE;
    }
}

BOOLEAN
KProcessLookup (
    _In_ HANDLE processId,
    _Out_writes_(bufChars) PWSTR buf,
    _In_ ULONG bufChars
    )
{
    KIRQL   irql;
    ULONG   i;
    BOOLEAN found = FALSE;

    if (buf == NULL || bufChars == 0) {
        return FALSE;
    }
    buf[0] = L'\0';

    KeAcquireSpinLock(&gProcessLock, &irql);
    for (i = 0; i < KPROCESS_MAX_ENTRIES; i++) {
        if (gProcessTable[i].pid == processId) {
            ULONG srcChars = 0;

            /* 扫描定界在槽容量内——抄录路径保证 NUL 终止，但查询面
             * 不盲信（防内存损坏时越界读） */
            while (srcChars < RS_PROCESS_MAX &&
                   gProcessTable[i].imagePath[srcChars] != L'\0') {
                srcChars++;
            }
            /* 空路径（ImageFileName 为 NULL 的系统内核态进程）语义
             * 是「已见该 PID 但路径未知」——按未命中返回，buf 已清零 */
            if (srcChars > 0 && srcChars + 1 <= bufChars) {
                RtlCopyMemory(buf, gProcessTable[i].imagePath,
                              (srcChars + 1) * sizeof(WCHAR));
                found = TRUE;
            }
            break;
        }
    }
    KeReleaseSpinLock(&gProcessLock, irql);

    return found;
}

/* ------------------------------------------------------------------ */
/* 发起链查询（issue #27）：一次原子快照拷出 owner 映像 + 祖先链。      */
/* 拷贝在锁内完成（与 KProcessLookup 同例——出锁后调用方独占快照，       */
/* 表内槽位此后的复用/清零不影响已拷出的行）。                          */
/* ------------------------------------------------------------------ */
BOOLEAN
KProcessLookupWithChain (
    _In_ HANDLE processId,
    _Out_writes_(bufChars) PWSTR buf,
    _In_ ULONG bufChars,
    _Out_writes_(RS_KCHAIN_MAX) WCHAR (*chain)[RS_PROCESS_MAX],
    _Out_ ULONG *chainLen
    )
{
    KIRQL   irql;
    ULONG   i;
    BOOLEAN found = FALSE;

    if (chainLen == NULL) {
        return FALSE;
    }
    *chainLen = 0;
    if (buf == NULL || bufChars == 0) {
        return FALSE;
    }
    buf[0] = L'\0';
    if (chain != NULL) {
        ((WCHAR (*)[RS_PROCESS_MAX])chain)[0][0] = L'\0';
    }

    KeAcquireSpinLock(&gProcessLock, &irql);
    for (i = 0; i < KPROCESS_MAX_ENTRIES; i++) {
        if (gProcessTable[i].pid == processId) {
            ULONG srcChars = 0;

            while (srcChars < RS_PROCESS_MAX &&
                   gProcessTable[i].imagePath[srcChars] != L'\0') {
                srcChars++;
            }
            if (srcChars > 0 && srcChars + 1 <= bufChars) {
                RtlCopyMemory(buf, gProcessTable[i].imagePath,
                              (srcChars + 1) * sizeof(WCHAR));
                found = TRUE;

                /* 链快照随命中一并拷出：调用方给 chain 缓冲才拷，
                 * NULL 则只回 chainLen（上层可按长度决策再分配） */
                *chainLen = gProcessTable[i].chainLen;
                if (chain != NULL && gProcessTable[i].chainLen > 0) {
                    RtlCopyMemory(chain, gProcessTable[i].chain,
                                  gProcessTable[i].chainLen *
                                  RS_PROCESS_MAX * sizeof(WCHAR));
                }
            }
            break;
        }
    }
    KeReleaseSpinLock(&gProcessLock, irql);

    return found;
}
