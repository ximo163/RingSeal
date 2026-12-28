/*
 * RingSeal.c — RingSeal.sys 入口与启动序（原 issue #1 的 Driver.c，
 * issue #2 起按 issue 命名）。
 *
 * 启动序（DriverEntry）：
 *   KRulesInit → KLogInit → KProcessInit（注册进程通知）→
 *   FltRegisterFilter → NetStart（WFP 联网管控面，issue #4）→
 *   KTrafficStart（流量统计面，issue #27——NetStart 之后起：
 *   复用其 WFP 注册锚设备对象）→ KCommInit（通信口）→ FltStartFiltering
 * 卸载序（RsFilterUnload，严格逆序）：
 *   KTrafficStop（解注册六层 callout、flow 上下文经引擎回调清空、
 *   快照释放——必须先于 NetStop：注册锚设备对象由 NetOps 持有并
 *   在 NetStop 尾部销毁，KTraffic 的 callout 解注册在锚销毁后才
 *   执行即引擎持悬垂锚）→ NetStop（排空在途挂起→解注册 callout
 *   →锚回收）→ FltCloseCommunicationPort（KCommUninit）→
 *   FltUnregisterFilter → KProcessUninit → KRules/KLog 清理
 *
 * KTraffic 的次序位成文（issue #27「NetStart 之后起、逆序停并排空」）：
 * 启动在 NetStart 之后——注册锚是 NetOps 的设备对象，锚不在则
 * callout 注册无附着。停止按严格逆序在 NetStop 之前——除锚生命
 * 周期约束外，统计面本身无 pend 无等待、不依赖 KComm/KProcess
 * （进程映像查询只在流建立 classify 读取，KProcessUninit 在后
 * 仍在位），解注册契约即排空（引擎保证回调面清尽后返回）。
 * 与 NetOps 的弹框排空无相互依赖——两面独立收敛。
 *
 * 注册表参数（RtlQueryRegistryValues 读 HKLM\SYSTEM\CurrentControlSet\
 * Services\RingSeal\Parameters 下两值；键缺失用缺省，不算错误）：
 *   AskTimeoutMs   — KCommAsk 等待服务回执毫秒数，缺省 20000
 *   DefaultAction  — 服务不可达/超时的缺省动作（0=allow 1=block），缺省 0
 *
 * 内核态铁律：禁 CRT、禁浮点；每条错误分支必须有清理。
 */

#include "RingSeal.h"

/* 跨 DriverEntry/卸载回调共享的 filter 句柄 */
static PFLT_FILTER g_RsFilter = NULL;

ULONG  gAskTimeoutMs  = 20000;      /* 缺省 20 秒 */
RS_U32 gDefaultAction = RS_ACTION_ALLOW;
RS_STATS gStats;

DRIVER_INITIALIZE DriverEntry;

NTSTATUS
RsFilterUnload (
    _In_ FLT_FILTER_UNLOAD_FLAGS Flags
    );

#ifdef ALLOC_PRAGMA
    #pragma alloc_text(INIT, DriverEntry)
    #pragma alloc_text(PAGE, RsFilterUnload)
#endif

/* ------------------------------------------------------------------ */
/* 操作表（issue #3 文件拦截面）：三个 IRP_MJ 挂 pre-op，post 全空       */
/* （不需要完成后处理——决策全在 pre 面给出）。CREATE 拦读写意图打开，    */
/* WRITE 复查已开文件写，SET_INFORMATION 拦改名/删除/基础属性修改。      */
/* ------------------------------------------------------------------ */
CONST FLT_OPERATION_REGISTRATION RsCallbacks[] = {
    { IRP_MJ_CREATE,
      0,
      RsPreCreate,
      NULL },
    { IRP_MJ_WRITE,
      0,
      RsPreWrite,
      NULL },
    { IRP_MJ_SET_INFORMATION,
      0,
      RsPreSetInfo,
      NULL },
    { IRP_MJ_OPERATION_END }
};

/* ------------------------------------------------------------------ */
/* 卸载回调：按启动逆序清理。通信口先关（不再收新消息、断开在途           */
/* 询问），随后解注册 filter（回调面全停），最后进程表与规则/日志        */
/* 复位。任何一步失败不跳过后续步骤——卸载路径不把半清理状态留给          */
/* 内核。                                                              */
/* ------------------------------------------------------------------ */
NTSTATUS
RsFilterUnload (
    _In_ FLT_FILTER_UNLOAD_FLAGS Flags
    )
{
    UNREFERENCED_PARAMETER(Flags);

    /* KTrafficStop 先于 NetStop（次序理由见文件头注）：注册锚
     * 设备对象由 NetOps 持有，流量面的六只 callout 必须在锚回收
     * 前解注册。两面独立收敛、无相互依赖。未启动（KTrafficStart
     * 失败/未走到）时幂等空转。 */
    KTrafficStop();
    /* NetStop 次位（理由见文件头注旧文）：排空在途挂起的履行依赖
     * KCommAsk 与进程映像表，两者都还在位。WFP 面未启动
     * （NetStart 失败/未走到）时 NetStop 幂等空转。 */
    NetStop();
    KCommUninit();
    FltUnregisterFilter(g_RsFilter);
    g_RsFilter = NULL;
    KProcessUninit();
    KRulesUninit();
    KLogUninit();
    return STATUS_SUCCESS;
}

CONST FLT_REGISTRATION RsFilterRegistration = {
    sizeof(FLT_REGISTRATION),   //  Size
    FLT_REGISTRATION_VERSION,   //  Version
    0,                          //  Flags
    NULL,                       //  Context
    RsCallbacks,                //  Operation callbacks
    RsFilterUnload,             //  FilterUnload
    NULL,                       //  InstanceSetup
    NULL,                       //  InstanceQueryTeardown
    NULL,                       //  InstanceTeardownStart
    NULL,                       //  InstanceTeardownComplete
    NULL,                       //  GenerateFileName
    NULL,                       //  GenerateDestinationFileName
    NULL                        //  NormalizeNameComponent
};

/* ------------------------------------------------------------------ */
/* 注册表参数读取：RTL_QUERY_REGISTRY_TABLE 两槽 + 终止槽。              */
/* 键缺失/值缺失用缺省（模块全局初值），查询失败不算错误——取舍成文：     */
/* 参数面是部署方收紧手段，部署方不配则按缺省策略运行，不为缺参          */
/* 拒绝加载驱动。                                                      */
/* ------------------------------------------------------------------ */
static void
RsReadRegistryParams (
    _In_ PUNICODE_STRING RegistryPath
    )
{
    NTSTATUS               status;
    RTL_QUERY_REGISTRY_TABLE queryTable[3];
    UNICODE_STRING         paramsPath;
    WCHAR                  paramsBuf[512];
    ULONG                  askTimeout = 20000;
    ULONG                  defaultAction = RS_ACTION_ALLOW;

    /* Parameters 子键全路径 = RegistryPath + L"\\Parameters"。
     * UNICODE_STRING 不要求 NUL 终止，但 RtlQueryRegistryValues 的
     * ABSOLUTE 路径参数是 PCWSTR——必须手工保证终止符（缓冲 512
     * 宽字符远大于注册表路径实测长度，拼接失败时已 return）。 */
    paramsPath.Buffer        = paramsBuf;
    paramsPath.Length        = 0;
    paramsPath.MaximumLength = sizeof(paramsBuf);
    RtlZeroMemory(paramsBuf, sizeof(paramsBuf));
    RtlCopyUnicodeString(&paramsPath, RegistryPath);
    status = RtlAppendUnicodeToString(&paramsPath, L"\\Parameters");
    if (!NT_SUCCESS(status)) {
        return;
    }
    /* RtlCopyUnicodeString/RtlAppendUnicodeToString 只更新 Length 不写
     * 终止符；缓冲已预先清零且拼接后 Length 必然小于 MaximumLength
     * （否则 Append 已失败），故 Buffer[Length/2] 处必为 NUL。 */
    paramsBuf[paramsPath.Length / sizeof(WCHAR)] = L'\0';

    RtlZeroMemory(queryTable, sizeof(queryTable));
    queryTable[0].QueryRoutine = NULL;
    queryTable[0].Flags        = RTL_QUERY_REGISTRY_DIRECT |
                                 RTL_QUERY_REGISTRY_TYPECHECK;
    queryTable[0].Name         = L"AskTimeoutMs";
    queryTable[0].EntryContext = &askTimeout;
    queryTable[0].DefaultType  = REG_DWORD;
    queryTable[0].DefaultData  = &askTimeout;
    queryTable[0].DefaultLength = sizeof(askTimeout);

    queryTable[1].QueryRoutine = NULL;
    queryTable[1].Flags        = RTL_QUERY_REGISTRY_DIRECT |
                                 RTL_QUERY_REGISTRY_TYPECHECK;
    queryTable[1].Name         = L"DefaultAction";
    queryTable[1].EntryContext = &defaultAction;
    queryTable[1].DefaultType  = REG_DWORD;
    queryTable[1].DefaultData  = &defaultAction;
    queryTable[1].DefaultLength = sizeof(defaultAction);
    /* queryTable[2] 全零即终止槽 */

    /* 第二参 NULL：直接以全路径查（不用相对键），Parameters 子键
     * 不存在时查询失败——按缺省运行，不算错误 */
    status = RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE,
                                    paramsPath.Buffer,
                                    queryTable,
                                    NULL,
                                    NULL);
    UNREFERENCED_PARAMETER(status);

    /* 取值域钳制：超时 0 无意义（入即超时），钳到缺省；
     * DefaultAction 只认 0/1，域外按缺省 allow。
     * 注：值缺失时 RtlQueryRegistryValues 把 DefaultData 抄进
     * EntryContext（这里 DefaultData 与初值同槽，抄了也是原值）；
     * 整个 Parameters 键缺失时查询失败、变量保持初值——两路殊途
     * 同归到缺省，不算错误。 */
    if (askTimeout == 0) {
        askTimeout = 20000;
    }
    if (defaultAction != RS_ACTION_ALLOW && defaultAction != RS_ACTION_BLOCK) {
        defaultAction = RS_ACTION_ALLOW;
    }

    gAskTimeoutMs  = askTimeout;
    gDefaultAction = (RS_U32)defaultAction;
}

/* ------------------------------------------------------------------ */
/* DriverEntry：启动序见文件头注。每一步失败按逆序清掉已完成的步——      */
/* 半初始化驱动留在内核里是蓝屏级缺陷。                                */
/* ------------------------------------------------------------------ */
NTSTATUS
DriverEntry (
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PUNICODE_STRING RegistryPath
    )
{
    NTSTATUS status;

    RsReadRegistryParams(RegistryPath);

    KRulesInit();
    KLogInit();

    status = KProcessInit();
    if (!NT_SUCCESS(status)) {
        /* 进程通知注册失败：无已注册对象，直接败退
         *（规则/日志是静态初始化，无清理面） */
        return status;
    }

    status = FltRegisterFilter(DriverObject,
                               &RsFilterRegistration,
                               &g_RsFilter);
    if (!NT_SUCCESS(status)) {
        KProcessUninit();
        return status;
    }

    /* NetStart：WFP 联网管控面（issue #4）。FwpsCalloutRegister1 的
     * deviceObject 参数是「本驱动的设备对象」——minifilter 体系不为
     * 本驱动另立设备对象，故按 WFP callout 驱动的通行做法（MSDN
     * WFPSampler 同例）在 NetStart 内部 IoCreateDevice 一只无名
     * 控制设备对象，生命周期随 NetStop 回收（见 NetOps.c 头注）。 */
    status = NetStart(DriverObject);
    if (!NT_SUCCESS(status)) {
        FltUnregisterFilter(g_RsFilter);
        g_RsFilter = NULL;
        KProcessUninit();
        return status;
    }

    /* KTrafficStart（issue #27）：NetStart 之后起——复用 NetOps 的
     * WFP 注册锚设备对象（锚必然在位：NetStart 刚成功）。锚 NULL
     * 是内部矛盾（NetStart 成功即锚在），按失败回滚处理不猜。 */
    {
        PDEVICE_OBJECT anchor = NetGetDeviceObject();

        if (anchor == NULL) {
            NetStop();
            FltUnregisterFilter(g_RsFilter);
            g_RsFilter = NULL;
            KProcessUninit();
            return STATUS_UNSUCCESSFUL;
        }
        status = KTrafficStart(anchor);
        if (!NT_SUCCESS(status)) {
            NetStop();
            FltUnregisterFilter(g_RsFilter);
            g_RsFilter = NULL;
            KProcessUninit();
            return status;
        }
    }

    status = KCommInit(g_RsFilter);
    if (!NT_SUCCESS(status)) {
        KTrafficStop();
        NetStop();
        FltUnregisterFilter(g_RsFilter);
        g_RsFilter = NULL;
        KProcessUninit();
        return status;
    }

    status = FltStartFiltering(g_RsFilter);
    if (!NT_SUCCESS(status)) {
        KCommUninit();
        KTrafficStop();
        NetStop();
        FltUnregisterFilter(g_RsFilter);
        g_RsFilter = NULL;
        KProcessUninit();
        return status;
    }

    return STATUS_SUCCESS;
}
