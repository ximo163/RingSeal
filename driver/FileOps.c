/*
 * FileOps.c — 文件拦截面（issue #3）：三个 pre-callback + 共用决策路径。
 *
 * 拦截哪些操作：
 *   - IRP_MJ_CREATE：DesiredAccess 映射读写意图——含 GENERIC_READ/
 *     FILE_READ_DATA → READ，含 GENERIC_WRITE/FILE_WRITE_DATA → WRITE，
 *     两者同有按写报（写是更重的动作）。属性位/删除位等不含读写数据
 *     意图的打开不在本面（op=0 放行）；改名/删除意图由 SET_INFORMATION
 *     面兜住——没有 DELETE/写属性的句柄根本递不出 Disposition/Rename。
 *   - IRP_MJ_WRITE：对已打开文件复查写意图（流句柄名走名缓存）。
 *   - IRP_MJ_SET_INFORMATION：改名/删除/基础属性 → MODIFY，其余放行。
 *
 * 决策路径（三回调共用 RsFileDecide，见函数头注）。
 *
 * 三条硬边界（issue「边界与陷阱」节，review 必查）：
 *   1. 分页 IO 直接放行且不弹框（RsPreWrite 首检 Iopb->IrpFlags &
 *      IRP_PAGING_IO）——分页写来自内存管理器/缓存管理器，等用户态
 *      回执是全机死锁级缺陷；
 *   2. 系统进程/自家组件旁路（决策路径首步 RsIsSystemBypass，名单
 *      在 KProcess，本单不重写）——弹框等待期间服务与弹框自身的文件
 *      IO 必须径直放行；
 *   3. KCommAsk 的 IRQL 防御（非 PASSIVE 直接缺省动作，KComm.c 实现）
 *      ——pre-create 恒 PASSIVE，弹框等待安全；WRITE/SETINFO 存在非
 *      PASSIVE 可达路径时，等价处理已在 KCommAsk 先行。
 *
 * 名字获取（issue 指定旗标）：
 *   - create：NORMALIZED | QUERY_ALWAYS_ALLOW_CACHE_LOOKUP——名缓存
 *     未热且当前可安全查询时 fltmgr 查文件系统并缓存；不可安全查询
 *     （TopLevelIrp 非空、APC 禁用等）时按 cache miss 失败；
 *   - write/setinfo：NORMALIZED | QUERY_CACHE_ONLY——文件已打开，只查
 *     名缓存不碰文件系统（create 面询成功的名字已入缓存，热路径
 *     命中；FltGetFileNameInformation 契约 IRQL ≤ APC，越界调用按
 *     STATUS_FLT_INVALID_NAME_REQUEST 干净失败）。
 *   取名失败一律放行不误伤可用性（issue 铁则）；create 失败的访问由
 *   WRITE/SETINFO 复查面兜底。超长规范化名截断到容量-1 保 NUL——
 *   匹配/询问/落规则/日志用同一截断形，同一路径的后续访问截得同串，
 *   规则仍然命中（两条超长路径共享同一截断前缀时互撞，病态输入，
 *   取舍成文）。
 *
 * 日志（KLogAdd）：被拦截（规则命中 block）与被弹框（实际发出询问）
 * 的访问入日志，action 取本次实际执行的动作；放行不记，防刷屏。
 *
 * 内核态铁律：禁 CRT（字符串 RtlStringCch*、内存 Rtl*Memory）、禁浮点；
 * 分配 ExAllocatePool2 非分页 + RS_TAG，每条错误分支有清理。询问缓冲
 * RS_KERNEL_ASK 约 4KB，走池不放栈。
 */

#include "RingSeal.h"

/* 待决序号（文件面）：单调 +1，从 1 起（0 与日志游标语义一致留作无效位）。
 * RS_KERNEL_ASK.serial 由调用方（本模块）分配、回执原样带回、KCommAsk
 * 校验对应（KComm.c）。 */
static volatile LONG64 gFileAskSerial = 0;

/* 内核自落规则（*ALL/*TARGET 回执）的 serial 标记位：最高位置一、低位
 * 带待决序号。服务是规则序号的唯一权威（RingSeal.h KRulesAdd 注），
 * 内核自落规则若复用服务序号空间，RULES_DEL 按 serial 删时会互相误删；
 * 标记位把两个空间隔开。全量同步 CLEAR 时按设计整体重置。 */
#define RS_KRULE_LOCAL_FLAG 0x8000000000000000ULL

/* DesiredAccess 只认读写数据位（issue #3 映射） */
#define RS_CREATE_READ_BITS  (GENERIC_READ  | FILE_READ_DATA)
#define RS_CREATE_WRITE_BITS (GENERIC_WRITE | FILE_WRITE_DATA)

/* ------------------------------------------------------------------ */
/* DesiredAccess → 操作类别：两者同有按写报；无读写数据意图返回 0。      */
/* ------------------------------------------------------------------ */
static RS_U32
RsMapCreateAccess (
    _In_ ACCESS_MASK desiredAccess
    )
{
    if ((desiredAccess & RS_CREATE_WRITE_BITS) != 0) {
        return RS_FILEOP_WRITE;
    }
    if ((desiredAccess & RS_CREATE_READ_BITS) != 0) {
        return RS_FILEOP_READ;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* SetInformation 类别 → 操作类别：改名/删除/基础属性 → MODIFY，
 * 其余放行（issue 明令）。issue 所列 FileDeleteInformation 在 WDK 的
 * FILE_INFORMATION_CLASS 无此成员——删除语义由 FileDispositionInformation
 * {,Ex} 承载，两者都入 MODIFY 集（Ex 是 POSIX 式删除，同为删除意图）。
 * 长度类（FileEndOfFileInformation 等）不在此集：截断/扩长需要写打开，
 * 该意图已在 create 面报过。
 * ------------------------------------------------------------------ */
static RS_U32
RsMapSetInfoClass (
    _In_ FILE_INFORMATION_CLASS infoClass
    )
{
    switch (infoClass) {
    case FileRenameInformation:
    case FileRenameInformationEx:
    case FileDispositionInformation:
    case FileDispositionInformationEx:
    case FileBasicInformation:
        return RS_FILEOP_MODIFY;
    default:
        return 0;
    }
}

/* ------------------------------------------------------------------ */
/* 规范化名 → 定长 C 串（超长截断保 NUL）。取名失败/空名返回 FALSE，
 * 调用方按「取名失败放行」铁则处理。Name 是 UNICODE_STRING：Buffer
 * 不保证 NUL 终止，按 Length 截拷、手工终止。
 * ------------------------------------------------------------------ */
static BOOLEAN
RsGetFileName (
    _In_ PFLT_CALLBACK_DATA Data,
    _In_ ULONG nameOptions,
    _Out_writes_(capChars) PWSTR dst,
    _In_ ULONG capChars
    )
{
    NTSTATUS                   status;
    PFLT_FILE_NAME_INFORMATION nameInfo;
    ULONG                      cch;
    ULONG                      n;
    BOOLEAN                    ok = FALSE;

    status = FltGetFileNameInformation(Data, nameOptions, &nameInfo);
    if (!NT_SUCCESS(status)) {
        return FALSE;
    }

    cch = nameInfo->Name.Length / sizeof(WCHAR);
    if (cch != 0) {
        n = cch;
        if (n >= capChars) {
            n = capChars - 1;    /* 截断保 NUL 位（取舍见文件头注） */
        }
        RtlCopyMemory(dst, nameInfo->Name.Buffer, n * sizeof(WCHAR));
        dst[n] = L'\0';
        ok = TRUE;
    }
    /* 用完即释（issue 铁则）；ok=FALSE 的空名视同取名失败 */
    FltReleaseFileNameInformation(nameInfo);
    return ok;
}

/* ------------------------------------------------------------------ */
/* *ALL/*TARGET 回执 → 常驻规则入表：KRuleFromDecision 翻译、KRulesAdd
 * 落表。翻译/入表失败不改变本次动作（决策方向由回执值自身携带，调用
 * 方另行折算），仅少落一条规则——同类访问下次再问，宁重问不错杀。
 * ------------------------------------------------------------------ */
static void
RsApplyDecisionRule (
    _In_ RS_U32 decision,
    _In_ RS_U64 askSerial,
    _In_ PCWSTR process,
    _In_ PCWSTR target
    )
{
    RS_U32 action;
    RS_U32 flags;
    WCHAR   ruleProcess[RS_PROCESS_MAX];
    WCHAR   ruleTarget[RS_TARGET_MAX];

    if (!KRuleFromDecision(decision, RS_KIND_FILE, process, target,
                           &action, &flags, ruleProcess, ruleTarget)) {
        /* *_ONCE 不落规则；串超容量/映像未知（空串）同样翻不成——
         * 均为正常不落，本次照决不受影响 */
        return;
    }

    /* 入表失败（表满/池短）：仅本条没落上，下次同类访问再问——
     * 安全方向收敛于重问，不静默改判 */
    (void)KRulesAdd(RS_KRULE_LOCAL_FLAG | askSerial, action, RS_KIND_FILE,
                    ruleProcess, ruleTarget, flags);
}

/* ------------------------------------------------------------------ */
/* 决策路径（三回调共用一个函数）                                        */
/*   返回 STATUS_SUCCESS（放行）或 STATUS_ACCESS_DENIED（拒绝），调用方  */
/*   据此设 IoStatus 并选 FLT_PREOP 返回值。                            */
/*                                                                      */
/*   旁路表（RsIsSystemBypass）→ KRulesMatch：命中 allow/block 即决；   */
/*   无命中（-1）或规则动作 ask → 构造 RS_KERNEL_ASK → KCommAsk →     */
/*   回执六选域：*_ONCE 本次生效；*ALL/*TARGET 经 KRuleFromDecision     */
/*   落常驻规则 + 本次照决；契约外取值按 gDefaultAction，不猜。         */
/* ------------------------------------------------------------------ */
static NTSTATUS
RsFileDecide (
    _In_ RS_U32 op,
    _In_ RS_U64 access,
    _In_ ULONG processId,
    _In_ PCWSTR target
    )
{
    WCHAR           process[RS_PROCESS_MAX];
    LONG            matched;
    RS_U32          decision;
    RS_U32          finalAction;
    RS_KERNEL_ASK  *ask;
    RS_U64          askSerial;

    /* 请求方映像：进程通知表抄录（KProcess）。未知（槽满/系统内核态
     * 进程/创建早于驱动加载）为空串——空串不命中任何进程规则，走
     * 询问，宁问不漏（KProcess.c 头注既定取舍）。 */
    if (!KProcessLookup((HANDLE)(ULONG_PTR)processId, process, RS_PROCESS_MAX)) {
        process[0] = L'\0';
    }

    /* 硬边界 2：系统进程与自家组件旁路。弹框等待期间 RingSealSvc/
     * RingSealPop 自身的文件 IO 若被拦，弹框链路自锁死锁。 */
    if (RsIsSystemBypass(process)) {
        return STATUS_SUCCESS;
    }

    /* 规则面：命中 allow/block 即决。语义与 common/RsRules.c 逐字同源
     * （tests/test_match.c 是活文档）。目录树规则用户侧存成 …\ 前缀形
     * （RS_RULE_PREFIX），内核语义已在 KRules——此处规范化名原样送匹配。 */
    matched = KRulesMatch(RS_KIND_FILE, process, target);
    if (matched == RS_ACTION_ALLOW) {
        return STATUS_SUCCESS;                  /* 放行不记日志 */
    }
    if (matched == RS_ACTION_BLOCK) {
        KLogAdd(processId, RS_KIND_FILE, op, RS_ACTION_BLOCK, process, target);
        return STATUS_ACCESS_DENIED;
    }

    /* 无命中/ask：问服务。询问缓冲约 4KB 走非分页池（决策路径在
     * 非 PASSIVE 亦可达，分页内存越界访问是蓝屏级缺陷）。 */
    ask = (RS_KERNEL_ASK *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                           sizeof(RS_KERNEL_ASK), RS_TAG);
    if (ask == NULL) {
        /* 分配失败＝问不成，与「服务不可达」同语义：缺省动作
         * （gDefaultAction，部署方可经注册表收紧）。未问成不入日志
         * ——日志面只记被拦截与被弹框，这次两者都不是。 */
        return gDefaultAction == RS_ACTION_BLOCK ? STATUS_ACCESS_DENIED
                                                 : STATUS_SUCCESS;
    }

    askSerial = (RS_U64)InterlockedIncrement64(&gFileAskSerial);

    RtlZeroMemory(ask, sizeof(*ask));
    ask->msgType   = RS_MSG_ASK_FILE;
    ask->serial    = askSerial;
    ask->kind      = RS_KIND_FILE;
    ask->op        = op;
    ask->access    = access;    /* create=线程 DesiredAccess；write/setinfo 无此语义带 0 */
    ask->processId = processId;
    /* 两串均已 NUL 终止且长度受同容量约束，拷贝必然成功 */
    RtlStringCchCopyW(ask->process, RS_PROCESS_MAX, process);
    RtlStringCchCopyW(ask->target, RS_TARGET_MAX, target);

    /* 硬边界 3：KCommAsk 内部 IRQL 防御——非 PASSIVE 不等待直接缺省
     * 动作；超时/服务断开/回执串号错同样回落 gDefaultAction。 */
    decision = KCommAsk(ask);
    ExFreePoolWithTag(ask, RS_TAG);

    /* 回执六选域（KCommAsk 折叠后的返回域，见 RingSeal.h） */
    switch (decision) {
    case RS_DEC_ALLOW_ONCE:
        finalAction = RS_ACTION_ALLOW;
        break;
    case RS_DEC_BLOCK_ONCE:
        finalAction = RS_ACTION_BLOCK;
        break;
    case RS_DEC_ALLOW_ALL:
    case RS_DEC_BLOCK_ALL:
    case RS_DEC_ALLOW_TARGET:
    case RS_DEC_BLOCK_TARGET:
        RsApplyDecisionRule(decision, askSerial, process, target);
        finalAction = (decision == RS_DEC_ALLOW_ALL ||
                       decision == RS_DEC_ALLOW_TARGET)
                      ? RS_ACTION_ALLOW : RS_ACTION_BLOCK;
        break;
    default:
        /* 契约外决策值：按缺省动作，不猜 */
        finalAction = (gDefaultAction == RS_ACTION_BLOCK)
                      ? RS_ACTION_BLOCK : RS_ACTION_ALLOW;
        break;
    }

    /* 被弹框的访问入日志（含超时/不可达回落折成的缺省动作），
     * action 取本次实际执行的动作 */
    KLogAdd(processId, RS_KIND_FILE, op, finalAction, process, target);

    return finalAction == RS_ACTION_BLOCK ? STATUS_ACCESS_DENIED
                                          : STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* RsPreCreate — IRP_MJ_CREATE                                          */
/*   pre-create 恒 PASSIVE_LEVEL（fltmgr 契约），弹框等待可达面安全。    */
/* ------------------------------------------------------------------ */
FLT_PREOP_CALLBACK_STATUS
RsPreCreate (
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _Flt_CompletionContext_Outptr_ PVOID *CompletionContext
    )
{
    ACCESS_MASK desired;
    RS_U32      op;
    NTSTATUS    status;
    WCHAR       target[RS_TARGET_MAX];

    UNREFERENCED_PARAMETER(FltObjects);

    *CompletionContext = NULL;

    desired = Data->Iopb->Parameters.Create.SecurityContext->DesiredAccess;
    op = RsMapCreateAccess(desired);
    if (op == 0) {
        /* 无读写数据意图的打开不在本面；改名/删除经 setinfo 面兜住 */
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }

    if (!RsGetFileName(Data,
                       FLT_FILE_NAME_NORMALIZED |
                       FLT_FILE_NAME_QUERY_ALWAYS_ALLOW_CACHE_LOOKUP,
                       target, RS_TARGET_MAX)) {
        /* 取名失败放行（issue 铁则：不因取名失败误伤可用性）——
         * 名缓存未热且不可安全查文件系统时 fltmgr 报 cache miss；
         * 放行的访问由 WRITE/SETINFO 复查面兜底。 */
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }

    status = RsFileDecide(op, (RS_U64)desired,
                          FltGetRequestorProcessId(Data), target);
    if (!NT_SUCCESS(status)) {
        Data->IoStatus.Status      = status;    /* STATUS_ACCESS_DENIED */
        Data->IoStatus.Information  = 0;
        return FLT_PREOP_COMPLETE;
    }
    return FLT_PREOP_SUCCESS_NO_CALLBACK;
}

/* ------------------------------------------------------------------ */
/* RsPreWrite — IRP_MJ_WRITE                                            */
/*   对已打开文件复查写意图。分页 IO 铁律旁路（硬边界 1）。              */
/* ------------------------------------------------------------------ */
FLT_PREOP_CALLBACK_STATUS
RsPreWrite (
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _Flt_CompletionContext_Outptr_ PVOID *CompletionContext
    )
{
    NTSTATUS status;
    WCHAR    target[RS_TARGET_MAX];

    UNREFERENCED_PARAMETER(FltObjects);

    *CompletionContext = NULL;

    /* 硬边界 1：分页 IO 直接放行且不弹框——分页写在内存管理器的等待
     * 链上，弹框等待用户态回执是全机死锁级缺陷（issue 铁律）。 */
    if ((Data->Iopb->IrpFlags & IRP_PAGING_IO) != 0) {
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }

    if (!RsGetFileName(Data,
                       FLT_FILE_NAME_NORMALIZED | FLT_FILE_NAME_QUERY_CACHE_ONLY,
                       target, RS_TARGET_MAX)) {
        /* 流句柄名只走名缓存（issue 指定）：create 面询成的名字已入
         * 缓存，未热（句柄早于本驱动加载/名字从未询成）或 IRQL 越界
         * 时失败——放行，复查面缺一条不致命。 */
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }

    status = RsFileDecide(RS_FILEOP_WRITE, 0,
                          FltGetRequestorProcessId(Data), target);
    if (!NT_SUCCESS(status)) {
        Data->IoStatus.Status     = status;
        Data->IoStatus.Information = 0;
        return FLT_PREOP_COMPLETE;
    }
    return FLT_PREOP_SUCCESS_NO_CALLBACK;
}

/* ------------------------------------------------------------------ */
/* RsPreSetInfo — IRP_MJ_SET_INFORMATION                                */
/*   改名/删除/基础属性 → MODIFY；其余 setinfo 放行（issue 明令）。      */
/* ------------------------------------------------------------------ */
FLT_PREOP_CALLBACK_STATUS
RsPreSetInfo (
    _Inout_ PFLT_CALLBACK_DATA Data,
    _In_ PCFLT_RELATED_OBJECTS FltObjects,
    _Flt_CompletionContext_Outptr_ PVOID *CompletionContext
    )
{
    FILE_INFORMATION_CLASS infoClass;
    RS_U32                 op;
    NTSTATUS               status;
    WCHAR                  target[RS_TARGET_MAX];

    UNREFERENCED_PARAMETER(FltObjects);

    *CompletionContext = NULL;

    infoClass = Data->Iopb->Parameters.SetFileInformation.FileInformationClass;
    op = RsMapSetInfoClass(infoClass);
    if (op == 0) {
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }

    /* 文件已打开，与 write 面同款只查名缓存（取舍见文件头注） */
    if (!RsGetFileName(Data,
                       FLT_FILE_NAME_NORMALIZED | FLT_FILE_NAME_QUERY_CACHE_ONLY,
                       target, RS_TARGET_MAX)) {
        return FLT_PREOP_SUCCESS_NO_CALLBACK;
    }

    status = RsFileDecide(RS_FILEOP_MODIFY, 0,
                          FltGetRequestorProcessId(Data), target);
    if (!NT_SUCCESS(status)) {
        Data->IoStatus.Status     = status;
        Data->IoStatus.Information = 0;
        return FLT_PREOP_COMPLETE;
    }
    return FLT_PREOP_SUCCESS_NO_CALLBACK;
}
