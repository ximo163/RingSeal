/*
 * KComm.c — 与用户态服务的通信口 \RingSealPort。
 *
 * 安全模型取舍：ConnectNotify 校验连接方进程映像名必须是
 * RingSealSvc.exe（服务本体），非服务拒连接。映像名校验不是强认证
 * （恶意软件可改名仿冒）——v1 阶段取舍成文：本地管控场景下攻击面
 * 是「已在本机的进程仿冒服务名拉内核规则面」，纵深留给后续签名/
 * 会话校验功能单；本层至少挡住误连与随便连。
 *
 * 消息分派（MessageNotifyCallback）：服务 → 内核五种请求。
 * 一切长度不符（InLen 不够装请求体 / OutLen 不够装应答体）一律
 * STATUS_BUFFER_OVERFLOW，不猜不截——契约层定宽布局，截断应答对
 * 服务是毒数据。
 *
 * KCommAsk：FltSendMessage 同步等服务回执，超时/服务不可达/非
 * PASSIVE_LEVEL 一律回落 gDefaultAction（注册表可配，缺省 allow——
 * 取舍：管控面不可用时放行优先于卡死桌面，拒绝式缺省留给部署方
 * 用注册表收紧）。
 */

#include "RingSeal.h"

/* 口名：RS_PORT_NAME 是 ASCII 窄串契约（RsProto.h），内核侧手工铺
 * 宽串等价物——纯 ASCII 零扩展无损 */
static const WCHAR gPortNameBuf[] = L"\\RingSealPort";

static PFLT_FILTER      gCommFilter = NULL;
static PFLT_PORT        gServerPort = NULL;
static PFLT_PORT        gClientPort = NULL;
static volatile LONG    gServiceConnected = 0;

/* ------------------------------------------------------------------ */
/* 连接方映像名提取：取进程对象 → SeLocateProcessImageName → 末段比较。 */
/* 连接回调是 PASSIVE_LEVEL（fltmgr 保证），用进程句柄合法。             */
/* ------------------------------------------------------------------ */
static BOOLEAN
KCommClientIsService (
    _In_ PEPROCESS process
    )
{
    NTSTATUS         status;
    PUNICODE_STRING  imageName = NULL;
    BOOLEAN          ok = FALSE;
    static const WCHAR svcName[] = L"RingSealSvc.exe";

    /* SeLocateProcessImageName 直接吃 PEPROCESS，无需开句柄。
     * 返回的 UNICODE_STRING 结构体由系统分配、调用方 ExFreePool
     * 释放（PASSIVE_LEVEL 限定——ConnectNotify 由 fltmgr 保证
     * PASSIVE，合法）。 */
    status = SeLocateProcessImageName(process, &imageName);
    if (!NT_SUCCESS(status) || imageName == NULL) {
        return FALSE;
    }

    /* 末段映像名（最后一个 '\\' 之后），忽略大小写整串比较。
     * 比较域是 [baseStart, end)：UNICODE_STRING 的 Length 语义，
     * 不依赖 NUL 终止。 */
    {
        PCWSTR p         = imageName->Buffer;
        ULONG  end       = imageName->Length / sizeof(WCHAR);
        ULONG  baseStart = 0;
        ULONG  nameLen;
        ULONG  svcLen;
        ULONG  i;

        for (i = 0; i < end; i++) {
            if (p[i] == L'\\' && i + 1 < end) {
                baseStart = i + 1;
            }
        }
        nameLen = end - baseStart;
        for (svcLen = 0; svcName[svcLen] != L'\0'; svcLen++) {
        }

        if (nameLen == svcLen) {
            ok = TRUE;
            for (i = 0; i < svcLen; i++) {
                WCHAR ca = p[baseStart + i];
                WCHAR cb = svcName[i];

                if (ca >= L'a' && ca <= L'z') {
                    ca = (WCHAR)(ca - L'a' + L'A');
                }
                if (cb >= L'a' && cb <= L'z') {
                    cb = (WCHAR)(cb - L'a' + L'A');
                }
                if (ca != cb) {
                    ok = FALSE;
                    break;
                }
            }
        }
    }

    ExFreePool(imageName);
    return ok;
}

/* ------------------------------------------------------------------ */
/* 通信口三回调                                                        */
/* ------------------------------------------------------------------ */
static NTSTATUS
KCommConnectNotify (
    _In_ PFLT_PORT clientPort,
    _In_opt_ PVOID serverPortCookie,
    _In_reads_bytes_opt_(sizeOfContext) PVOID connectionContext,
    _In_ ULONG sizeOfContext,
    _Outptr_result_maybenull_ PVOID *connectionCookie
    )
{
    UNREFERENCED_PARAMETER(serverPortCookie);
    UNREFERENCED_PARAMETER(connectionCookie);
    UNREFERENCED_PARAMETER(connectionContext);
    UNREFERENCED_PARAMETER(sizeOfContext);

    /* 连接方校验：非 RingSealSvc.exe 拒连接 */
    if (!KCommClientIsService(PsGetCurrentProcess())) {
        return STATUS_ACCESS_DENIED;
    }

    /* 单服务连接：已有连接时拒第二个（服务只有一个实例；
     * 多连接没有消息路由语义，拒掉比猜好） */
    if (InterlockedCompareExchange(&gServiceConnected, 1, 0) != 0) {
        return STATUS_CONNECTION_ACTIVE;
    }

    gClientPort = clientPort;
    return STATUS_SUCCESS;
}

static VOID
KCommDisconnectNotify (
    _In_opt_ PVOID connectionCookie
    )
{
    UNREFERENCED_PARAMETER(connectionCookie);

    gClientPort = NULL;
    InterlockedExchange(&gServiceConnected, 0);
}

/* 串字段合法性校验：定宽数组内必须有 NUL 终止符——走线数据是
 * 服务→内核的输入，契约说 NUL 终止，但内核不盲信 */
static BOOLEAN
KCommStrValid (
    _In_reads_(capChars) const RS_WCHAR *s,
    _In_ ULONG capChars
    )
{
    ULONG i;

    for (i = 0; i < capChars; i++) {
        if (s[i] == 0) {
            return TRUE;
        }
    }
    return FALSE;
}

static NTSTATUS
KCommHandleUserMessage (
    _In_opt_ PVOID connectionCookie,
    _In_reads_bytes_opt_(inputLength) PVOID input,
    _In_ ULONG inputLength,
    _Out_writes_bytes_to_opt_(outputLength, *returnOutputLength) PVOID output,
    _In_ ULONG outputLength,
    _Out_opt_ ULONG *returnOutputLength
    )
{
    UNREFERENCED_PARAMETER(connectionCookie);

    if (returnOutputLength != NULL) {
        *returnOutputLength = 0;
    }

    if (input == NULL || inputLength < sizeof(RS_U32)) {
        /* 连消息类型字段都装不下的输入无从分派——按缓冲不符拒绝，
         * 与各级长度校验同语义（不猜不截） */
        return STATUS_BUFFER_OVERFLOW;
    }

    switch (*(RS_U32 *)input) {
    case RS_MSG_RULES_CLEAR:
        /* 无请求体参数、无应答体；OutLen 不足不在这级卡（应答为空） */
        KRulesClear();
        return STATUS_SUCCESS;

    case RS_MSG_RULES_SET: {
        /* 追加一批规则：请求体 = msgType + RS_WIRE_RULE[n]。
         * 布局契约：InLen 必须是 sizeof(RS_U32) + n*sizeof(RS_WIRE_RULE)
         * 的整段——模不为零即布局不符，按缓冲不符拒绝，不猜对齐。 */
        SIZE_T payload = (SIZE_T)inputLength - sizeof(RS_U32);
        ULONG  count;
        ULONG  i;
        RS_WIRE_RULE *rules;

        if (inputLength < sizeof(RS_U32) || payload == 0 ||
            payload % sizeof(RS_WIRE_RULE) != 0) {
            return STATUS_BUFFER_OVERFLOW;
        }
        /* SIZE_T→ULONG 显式收窄：payload 源自 ULONG inputLength，条数
         * 上界紧随其后的 RS_WIRE_RULES_MAX 校验钳住——值域不会溢出，
         * 但 MSVC 无法静态证明，C4242 须以显式转换显式收口 */
        count = (ULONG)(payload / sizeof(RS_WIRE_RULE));
        if (count > RS_WIRE_RULES_MAX) {
            return STATUS_BUFFER_OVERFLOW;
        }
        rules = (RS_WIRE_RULE *)((RS_U8 *)input + sizeof(RS_U32));

        for (i = 0; i < count; i++) {
            /* 串无 NUL 终止即病态输入：整批中断（已入表的不回滚，
             * 与 common rs_rules_parse 同语义——服务侧重同步用
             * CLEAR + 分批 SET，原子性在全量同步的序列级而非单批级） */
            if (!KCommStrValid(rules[i].process, RS_PROCESS_MAX) ||
                !KCommStrValid(rules[i].target, RS_TARGET_MAX)) {
                return STATUS_INVALID_PARAMETER;
            }
            if (!KRulesAdd(rules[i].serial, rules[i].action, rules[i].kind,
                           (PCWSTR)rules[i].process, (PCWSTR)rules[i].target,
                           rules[i].flags)) {
                return STATUS_UNSUCCESSFUL;
            }
        }
        return STATUS_SUCCESS;
    }

    case RS_MSG_RULES_DEL: {
        /* 请求体 = msgType + serial（RS_U64） */
        struct {
            RS_U32 msgType;
            RS_U32 pad;
            RS_U64 serial;
        } *req;

        if (inputLength < sizeof(*req)) {
            return STATUS_BUFFER_OVERFLOW;
        }
        req = (void *)input;
        if (!KRulesRemove(req->serial)) {
            return STATUS_NOT_FOUND;
        }
        return STATUS_SUCCESS;
    }

    case RS_MSG_LOG_PULL: {
        /* 请求体 = msgType + cursor（RS_U64）；应答体 = RS_LOG_BATCH */
        struct {
            RS_U32 msgType;
            RS_U32 pad;
            RS_U64 cursor;
        } *req;

        if (inputLength < sizeof(*req) ||
            output == NULL || outputLength < sizeof(RS_LOG_BATCH)) {
            return STATUS_BUFFER_OVERFLOW;
        }
        req = (void *)input;
        KLogPull(req->cursor, (RS_LOG_BATCH *)output);
        if (returnOutputLength != NULL) {
            *returnOutputLength = sizeof(RS_LOG_BATCH);
        }
        return STATUS_SUCCESS;
    }

    case RS_MSG_RULES_STATS: {
        /* 无请求体参数；应答体 = RS_WIRE_STATS */
        RS_WIRE_STATS *stats;

        if (output == NULL || outputLength < sizeof(RS_WIRE_STATS)) {
            return STATUS_BUFFER_OVERFLOW;
        }
        stats = (RS_WIRE_STATS *)output;
        stats->fileAsks    = (RS_U64)InterlockedCompareExchange64(&gStats.fileAsks, 0, 0);
        stats->fileBlocked = (RS_U64)InterlockedCompareExchange64(&gStats.fileBlocked, 0, 0);
        stats->netAsks     = (RS_U64)InterlockedCompareExchange64(&gStats.netAsks, 0, 0);
        stats->netBlocked  = (RS_U64)InterlockedCompareExchange64(&gStats.netBlocked, 0, 0);
        stats->rulesCount  = (RS_U64)KRulesCount();
        stats->reserved    = 0;
        if (returnOutputLength != NULL) {
            *returnOutputLength = sizeof(RS_WIRE_STATS);
        }
        return STATUS_SUCCESS;
    }

    case RS_MSG_TRAFFIC_PULL: {
        /* 请求体 = msgType + cursor（RS_U64）；应答体 = RS_WIRE_TRAFFIC_BATCH
         * ——与 LOG_PULL 同形的定宽布局（游标语义不同形：槽位下标
         * 非 serial，契约 RsProto.h 成文） */
        struct {
            RS_U32 msgType;
            RS_U32 pad;
            RS_U64 cursor;
        } *req;

        if (inputLength < sizeof(*req) ||
            output == NULL || outputLength < sizeof(RS_WIRE_TRAFFIC_BATCH)) {
            return STATUS_BUFFER_OVERFLOW;
        }
        req = (void *)input;
        KTrafficPull(req->cursor, (RS_WIRE_TRAFFIC_BATCH *)output);
        if (returnOutputLength != NULL) {
            *returnOutputLength = sizeof(RS_WIRE_TRAFFIC_BATCH);
        }
        return STATUS_SUCCESS;
    }

    case RS_MSG_PROXY_SYNC: {
        /* 请求体 = msgType + RS_WIRE_PROXY_SYNC 定宽整帧。帧内串的
         * NUL 终止校验在 KTrafficProxySync 内做（与规则面同例——
         * 走线输入不盲信）。覆盖式快照：imageCount/portCount 为 0
         * 即清空代理面（契约成文）。 */
        struct {
            RS_U32 msgType;
            RS_U32 pad;
            RS_WIRE_PROXY_SYNC syncMsg;
        } *req;

        if (inputLength < sizeof(*req)) {
            return STATUS_BUFFER_OVERFLOW;
        }
        req = (void *)input;
        return KTrafficProxySync(&req->syncMsg);
    }

    case RS_MSG_TRAFFIC_RESET:
        /* 无请求体参数、无应答体（与 RULES_CLEAR 同形） */
        KTrafficReset();
        return STATUS_SUCCESS;

    default:
        /* 未知消息类型：契约外的输入一律拒绝，不静默吞 */
        return STATUS_INVALID_MESSAGE;
    }
}

NTSTATUS
KCommInit (
    _In_ PFLT_FILTER filter
    )
{
    NTSTATUS     status;
    UNICODE_STRING portName;
    OBJECT_ATTRIBUTES oa;
    PSECURITY_DESCRIPTOR sd = NULL;

    gCommFilter = filter;

    /* 安全描述符取舍：默认 DACL（SYSTEM/Administrators 可连）+
     * ConnectNotify 的映像名校验共同把守——服务跑 SYSTEM，管理面
     * 在管理员域，普通用户无权直连内核口。内核态连接无需在 SD 上
     * 额外设防：minifilter 通信口体系只接受用户态
     * FilterConnectCommunicationPort 连接，内核态连接面架构上
     * 不存在。 */
    status = FltBuildDefaultSecurityDescriptor(&sd, FLT_PORT_ALL_ACCESS);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    RtlInitUnicodeString(&portName, gPortNameBuf);
    InitializeObjectAttributes(&oa,
                               &portName,
                               OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE,
                               NULL,
                               sd);

    status = FltCreateCommunicationPort(gCommFilter,
                                        &gServerPort,
                                        &oa,
                                        NULL,
                                        KCommConnectNotify,
                                        KCommDisconnectNotify,
                                        KCommHandleUserMessage,
                                        1);

    /* 安全描述符生命周期只覆盖创建调用（fltmgr 拷入对象头） */
    FltFreeSecurityDescriptor(sd);

    if (!NT_SUCCESS(status)) {
        gServerPort = NULL;
        return status;
    }
    return STATUS_SUCCESS;
}

void
KCommUninit (
    void
    )
{
    /* 逆序：先关服务口（不再接受新连接与新消息），再关客户端口
     * （断开在途询问）。无连接时两者皆为 NULL，关闭调用跳过。 */
    if (gServerPort != NULL) {
        FltCloseCommunicationPort(gServerPort);
        gServerPort = NULL;
    }
    if (gClientPort != NULL) {
        FltCloseClientPort(gCommFilter, &gClientPort);
        gClientPort = NULL;
    }
    gCommFilter = NULL;
    InterlockedExchange(&gServiceConnected, 0);
}

RS_U32
KCommAsk (
    _Inout_ RS_KERNEL_ASK *ask
    )
{
    NTSTATUS        status;
    RS_KERNEL_REPLY reply;
    ULONG           replyLen;
    LARGE_INTEGER   timeout;
    PFLT_PORT       port;

    /* 防御：非 PASSIVE_LEVEL 不能等待用户态回执（弹框等待只在
     * PASSIVE 安全——DISPATCH 上等待是全机冻结级缺陷），直接回落
     * 缺省动作 */
    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return gDefaultAction == RS_ACTION_BLOCK ? RS_DEC_BLOCK_ONCE : RS_DEC_ALLOW_ONCE;
    }

    if (ask == NULL) {
        return gDefaultAction == RS_ACTION_BLOCK ? RS_DEC_BLOCK_ONCE : RS_DEC_ALLOW_ONCE;
    }

    port = gClientPort;
    if (port == NULL) {
        /* 服务未连接：不可达路径，回落缺省动作 */
        return gDefaultAction == RS_ACTION_BLOCK ? RS_DEC_BLOCK_ONCE : RS_DEC_ALLOW_ONCE;
    }

    replyLen = sizeof(reply);
    RtlZeroMemory(&reply, sizeof(reply));

    /* 相对超时：100ns 单位负值 */
    timeout.QuadPart = -((LONGLONG)gAskTimeoutMs * 10000LL);

    /* 快照客户端口指针：与卸载路径的竞态由 fltmgr 的引用计数
     * 兜底（在途 FltSendMessage 阻止端口最终销毁），这里不做
     * 额外加锁——服务断开即失败回落，语义已闭合。 */
    status = FltSendMessage(gCommFilter,
                            &port,
                            ask,
                            sizeof(RS_KERNEL_ASK),
                            &reply,
                            &replyLen,
                            &timeout);

    /* 统计递增点（issue #2：Ask 调用即计 asks，回执 BLOCK 再计
     * blocked；file/net 按 ask->kind 分流）。asks 计在询问实际发出
     * 之后（FltSendMessage 已调用）——服务未连接/未到达的提前回落
     * 不计，因为那不是一次「问了」；已发出但超时/断开的计入，
     * 统计语义是「内核发出过几次询问」，不是「服务答了几次」。 */
    if (ask->kind == RS_KIND_NET) {
        InterlockedIncrement64(&gStats.netAsks);
    } else {
        InterlockedIncrement64(&gStats.fileAsks);
    }

    if (!NT_SUCCESS(status) || replyLen < sizeof(reply)) {
        /* 超时（STATUS_TIMEOUT）/ 服务断开 / 应答截断：一律回落缺省 */
        return gDefaultAction == RS_ACTION_BLOCK ? RS_DEC_BLOCK_ONCE : RS_DEC_ALLOW_ONCE;
    }

    /* 回执 serial 必须对应本询问——错序/串号是病态服务，
     * 不按它的决策走 */
    if (reply.serial != ask->serial) {
        return gDefaultAction == RS_ACTION_BLOCK ? RS_DEC_BLOCK_ONCE : RS_DEC_ALLOW_ONCE;
    }

    /* 回执折叠（file 面，issue #3）：服务 RS_KERNEL_REPLY.decision 槽
     * 直送弹框六决策 RS_DEC_*（契约复用，取舍见 RingSeal.h KCommAsk 注）。
     * 六决策域内原样带回调用方（ALL/TARGET 的落规则在 FileOps.c）；
     * 契约外的值不落回执面——按 allow 折叠（与「未问成」同方向，
     * 病态服务不改变放行语义）。blocked 统计口径不变：回执最终含
     * 禁止语义（BLOCK_ONCE/BLOCK_ALL/BLOCK_TARGET）即计——ALL/TARGET
     * 落常驻规则，后续同类访问走规则命中 block 不再问，统计计入
     * 首次；动作执行口径在 FileOps.c 按同谓词折算，两侧一致。 */
    switch (reply.decision) {
    case RS_DEC_ALLOW_ONCE:
        return RS_DEC_ALLOW_ONCE;
    case RS_DEC_BLOCK_ONCE:
    case RS_DEC_BLOCK_ALL:
    case RS_DEC_BLOCK_TARGET:
        if (ask->kind == RS_KIND_NET) {
            InterlockedIncrement64(&gStats.netBlocked);
        } else {
            InterlockedIncrement64(&gStats.fileBlocked);
        }
        return reply.decision;
    case RS_DEC_ALLOW_ALL:
    case RS_DEC_ALLOW_TARGET:
        return reply.decision;
    default:
        return RS_DEC_ALLOW_ONCE;
    }
}
