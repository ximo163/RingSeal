/*
 * NetOps.c — 联网管控（issue #4）：WFP callout 在 ALE_AUTH_CONNECT 层
 * （v4+v6）按「进程 + 目标 IP:port」判控——connect()/连接发起前判定。
 *
 * 判定路径（classifyFn，DISPATCH_LEVEL 可达——禁一切等待/IO/可分页）：
 *   再授权 classify 规则先行、无命中按去重窗口结论直返（见下）→
 *   metadataValues->processId → KProcessLookup 查映像 → 旁路表先行 →
 *   目标 = InFixedValues 的 IP_REMOTE_ADDRESS/PORT（v4/v6 各取）拼
 *   L"ip:port" 宽串（端口十进制；IP 字面量手工格式化——内核侧无
 *   RtlIpv4/6AddressToStringW 可用，见 RsNetFormatIpv4/6 头注）→
 *   KRulesMatch(RS_KIND_NET, …)：
 *     - 命中 → classify 体内直返 FWP_ACTION_PERMIT/BLOCK
 *       （Block 计数走 KCommAsk 回执口径——规则命中 block 的计数在
 *       netBlocked 之外的命中面不另计，与 file 面同例：统计计的是
 *       「被问」与「回执含禁止语义」）；
 *     - 无命中/ask → 异步挂起（FwpsPendClassify0 语义面）：ALE 层
 *       的规范悬置实现是 FwpsPendOperation0（completionHandle →
 *       completionContext，FwpsCompleteOperation0 完成后引擎触发
 *       再授权）——MSDN 把 pend-and-complete 统称 FwpsPendClassify0
 *       语义面，ALE  connect/listen/resource 三族的履行器即
 *       operation 这一对；挂起上下文（completionContext、flowId、
 *       layerId、目标串、映像、serial；非分页、自释放）投递给
 *       专用工作线程。
 *
 * 挂起履行（专用系统工作线程，PASSIVE_LEVEL）：
 *   上下文（completionContext/目标串/映像/serial，非分页、自释放）→
 *   线程调 KCommAsk（自带 gAskTimeoutMs 超时）→ 回执后：
 *     - *_ALL/*_TARGET 经 KRuleFromDecision 落常驻规则；
 *     - 本次结论（含 *_ONCE 与超时/不可达回落）在去重窗口登记——
 *       登记先于完成挂起，再授权重判零窗口差；
 *     - FwpsCompleteOperation0 完成挂起 → 引擎再授权 classify →
 *       规则命中即决；无命中按窗口结论直返——决策的载体是
 *       「常驻规则 + 窗口结论」双轨：常驻规则管跨连接（*_ALL/
 *       *_TARGET），窗口结论管本连接内的一次性语义（*_ONCE——
 *       一次连接一次问一次决，连接粒度即「本次」）。
 *   再授权与去重窗口（防重问雪崩）：同一 (进程, 目标) 在窗口
 *   （RS_NET_REASK_WINDOW_MS 毫秒）内已问过且结论是不落规则的
 *   （*_ONCE/超时回落）时，重授权 classify 按窗口结论直返 PERMIT/
 *   BLOCK——一次连接一次问一次决，弹框「本次」语义按连接粒度履行；
 *   窗口过期后同目标新连接按无命中重新走全路径。窗口内的在途
 *   （尚未出结论）重授权按缺省动作直返。严格按规则的跨连接拒连
 *   依赖常驻规则落表（*_ALL/*_TARGET），*_ONCE 的跨连接效应本
 *   就不存在——语义自闭合。
 *
 * 端口为 0 的匹配尝试（issue 明令）：raw/无传输端口感知的连接上
 *   目标串形如 L"1.2.3.4:0"。除整串匹配外额外试配 L"ip" 纯地址形
 *   （契约：纯 IP 无端口 = 该 IP 任意端口）——两条独立匹配尝试，
 *   表序首条命中即返回，与「任意端口」语义一致。
 *
 * 卸载安全（review 必查点，次序为什么是那个次序见 NetStop 头注）：
 *   在途挂起按引用计数 + 事件排空，排空前不删过滤器、不解注册
 *   callout——引擎握着 pended operation 的引用，callout 若在在途
 *   完成前解注册/卸载，完成回调落进已卸代码即蓝屏。
 *
 * 内核态铁律：禁 CRT、禁浮点；classify 体内零等待零 IO；
 * 每条错误分支有清理。所有慢操作只发生在工作线程（PASSIVE）。
 */

/* 头文件世界（编译面铁律，四轮 CI 同因早停后的定案——本轮按所有者
 * 2026-12-25 二版诊断修正，两个独立来源实证钉死）：
 *
 *   本 TU 与 driver/ 其余一切 TU 分灶：不引 RingSeal.h/fltKernel.h——
 *   ws2def 系类型世界与 fltKernel.h 的 ntifs 世界在同一翻译单元内
 *   不可调和（ws2ipdef/in6addr 与 ntifs 系同名定义撞车，attempt 1 已
 *   实证；微软全部 WFP callout 样例——inspect/msnmntr/WFPSampler——
 *   一律以 ntddk.h 开局、从不与 fltKernel.h 同单元，官方即分灶）。
 *   世界分离结论正确且保留，本轮唯一病灶是垫片路线本身：
 *   NetWfpShim.h 的 guard 空转把 ifdef.h 的类型定义全饿死
 *   （NET_LUID/NDIS_MEDIA_CONNECT_STATE/NET_IF_OPER_STATUS/
 *   NDIS_IF_COUNTED_STRING 等），ntddndis.h 当场断解析，
 *   ndis.h(1511) C1046 是断解析的级联——手工复刻 WDK 依赖图是
 *   打地鼠，垫片路线整体废除。
 *
 *   规范序（本 TU 唯一合法形态——微软官方 WFP 流层样例 msnmntr
 *   （Windows-driver-samples network/trans/msnmntr/sys/msnmntr.c，
 *   与本驱动层族同款）与商用产品 Portmaster 内核件
 *   （Safing/portmaster windows_kext/）双源实证：无 ndis.h、无垫片、
 *   无 fltKernel，WFP 头自引它要的一切，ndis/ws2def/ifdef 按 WDK
 *   自己的依赖图进 KM 口味）：
 *     #include <ntddk.h>       （纯内核世界底座——msnmntr 同序）
 *     #include <ntstrsafe.h>   （RtlStringCch* 宽串函数）
 *     #include <initguid.h>    （GUID 定义切换位——插在 ntddk 后、
 *        WFP 头前：ntddk 世界的 GUID 仍走 extern+ntoskrnl.lib 旧路
 *        零变化，fwpmk.h 的 FWPM_LAYER_* 值条目则落本 TU 定义；
 *        机制与证据链见下方 include 处块注）
 *     #include <fwpmk.h>       （管理面先行——msnmntr 序；FWPM_LAYER_*
 *        层 GUID 的 DEFINE_GUID 值条目就在本头，INITGUID 已开即落
 *        DECLSPEC_SELECTANY 定义体——TU 自足、零库依赖。旧注
 *        「定义在 fwpmk.lib、INITGUID 不得开」系失效前提：km 库
 *        目录既无 fwpmk.lib 亦无 uuid.lib（两轮 CI LNK1181 实锤），
 *        六版诊断改判 TU 自足，见 include 处块注）
 *     #include <fwpsk.h>       （callout/classify 面殿后——portmaster
 *        是 fwpsk 先/fwpmk 后的反序，两序皆有真实成功件，头自管
 *        依赖；本仓登记取 msnmntr 序）
 *
 *   C4201/C4214（ndis/ws2def 系头的无名结构/位域写法）由工程面统一
 *   关闭（RingSeal.vcxproj 两个配置的 DisableSpecificWarnings——WDK
 *   官方驱动模板标配，前轮 CI 日志 0 警告已证生效），只关这两号，
 *   /WX 与 Level4 不动。
 *
 *   跨世界桥接：file 面世界的内核服务（KRules/KLog/KComm/KProcess/
 *   RsIsSystemBypass/gDefaultAction）在本 TU 用手工 extern 声明——
 *   类型只用两方共通的 WCHAR/ULONG/BOOLEAN 底座，链接期解析，见
 *   本文件「外部服务声明」节。契约层 RsProto.h 是纯净类型头（RS_KERNEL
 *   分支只吃 UCHAR/ULONG64/WCHAR——ntddk.h 全供），两态可安全直引。 */
#include <ntddk.h>
#include <ntstrsafe.h>
/* GUID 数据面自足（六版诊断定案；依赖表全文见 RingSeal.vcxproj Link
 * 注释）：FWPM_LAYER_ALE_AUTH_CONNECT_V4/V6 是 km/fwpmk.h 内带值的
 * DEFINE_GUID 条目，无 INITGUID 时只落 extern 声明，而其定义体不在
 * 本工程可达的任何库——runner WDK 的 km\x64 目录既无 fwpmk.lib 也无
 * uuid.lib（两轮 CI 先后 LNK1181 cannot open input file 实锤）；MSDN
 * 旧页写的「Library: fwpmk.lib」是文档惯性，现行 DDI 条目（FwpmEngine
 * Open0/FwpmCalloutAdd0/FwpmFilterAdd0 三页）已改列 fwpkclnt.lib——
 * 只供函数面，不供 GUID 数据面。initguid.h（WDK shared/ 内生）把
 * guiddef.h 的 DEFINE_GUID 重展开为 DECLSPEC_SELECTANY 定义形：本 TU
 * 自落定义，链接期 COMDAT 合并零 LNK2005 面，未引用条目由 /OPT:REF
 * 裁除。闭合域逐头复核（fwpmk/fwpsk/fwpstypes/fwpmtypes/ndis 系/
 * ws2def 系/netioapi）唯 ntddndis.h 另带 GUID_NDIS_NDK_* 两条一并落
 * 定义——无名撞、selectany、未引用即裁。 */
#include <initguid.h>
#include <fwpmk.h>
#pragma warning(push)
#pragma warning(disable:4201)  /* fwpsk/ndis 自带无名 struct/union——msnmntr 样例同款局部关闭 */
#include <fwpsk.h>
#pragma warning(pop)

#define RS_KERNEL 1
#include "RsProto.h"

/* RPC_C_AUTHN_WINNT：FwpmEngineOpen0 的认证服务参数取值。该常量的
 * 正主在 rpcdce.h（RPC 面头），fwpmk.h 的包含链是否带它随 WDK
 * 版本而异——守卫式兜底：头里已有则不重定义，没有则本地定义同值。
 *（官方 WFP 驱动样例即以裸值 10 调 FwpmEngineOpen0，语义一致。） */
#ifndef RPC_C_AUTHN_WINNT
#define RPC_C_AUTHN_WINNT 10
#endif

/* 池标签（ExAllocatePool2 统一使用）：与 RingSeal.h 同值 'lnRS'——
 * 本 TU 不引 RingSeal.h（世界分离），标签值手工同铺；pooltag 审计
 * 面两世界共享同一标签是有意为之（同属一个驱动）。 */
#define RS_TAG 'lnRS'

/* ------------------------------------------------------------------ */
/* 外部服务声明（跨世界桥接——file 面世界的内核服务在本 TU 手工 extern，  */
/* 签名与 RingSeal.h 逐字一致；类型底座（WCHAR/HANDLE/BOOLEAN/ULONG/    */
/* RS_U32/RS_KERNEL_ASK）两方共通：ntddk.h + RsProto.h 已供。链接期     */
/* 解析到 KRules/KLog/KComm/KProcess/RingSeal 各 TU 的定义体。          */
/* _In_ 系 SAL 注记在 km 头已由 ntddk.h 链路带入，照写即原型完全        */
/* 一致型声明。                                                        */
/* ------------------------------------------------------------------ */
extern RS_U32 gDefaultAction;  /* 服务不可达/超时时的缺省动作（RingSeal.c） */

BOOLEAN KProcessLookup(_In_ HANDLE processId,
                       _Out_writes_(bufChars) PWSTR buf,
                       _In_ ULONG bufChars);
BOOLEAN RsIsSystemBypass(_In_ PCWSTR imagePath);
BOOLEAN KRulesAdd(_In_ RS_U64 serial, _In_ RS_U32 action, _In_ RS_U32 kind,
                  _In_ PCWSTR process, _In_ PCWSTR target, _In_ RS_U32 flags);
LONG    KRulesMatch(_In_ RS_U32 kind, _In_ PCWSTR process, _In_ PCWSTR target);
BOOLEAN KRuleFromDecision(_In_ RS_U32 decision, _In_ RS_U32 kind,
                          _In_ PCWSTR process, _In_ PCWSTR target,
                          _Out_ RS_U32 *action, _Out_ RS_U32 *flags,
                          _Out_writes_(RS_PROCESS_MAX) PWSTR outProcess,
                          _Out_writes_(RS_TARGET_MAX) PWSTR outTarget);
void    KLogAdd(_In_ RS_U32 processId, _In_ RS_U32 kind, _In_ RS_U32 op,
                _In_ RS_U32 action, _In_ PCWSTR process, _In_ PCWSTR target);
RS_U32  KCommAsk(_Inout_ RS_KERNEL_ASK *ask);

/* ------------------------------------------------------------------ */
/* 自家 GUID（v4/v6 各一对：callout 键 + 过滤器键；另加一个子层键）      */
/*   不可加 const：FWPS_CALLOUT1.calloutKey 是 GUID*（非 const 指针，   */
/*   fwpsk.h 原样如此）——const GUID 取址喂它在 C 模式下是 C4090       */
/*   （/W4+/WX 即错误）。GUID 统一按可写全局铺：取地址喂 const GUID*   */
/*   形参（Fwpm*DeleteByKey0 系）永远合法，反向才非法。               */
/* ------------------------------------------------------------------ */
static GUID RS_CALLOUT_CONNECT_V4 =
    { 0x5F2E4A81, 0x3C6D, 0x4B7E, { 0x9A, 0x10, 0x7E, 0x51, 0xA1, 0xC2, 0xD3, 0x01 } };
static GUID RS_CALLOUT_CONNECT_V6 =
    { 0x5F2E4A82, 0x3C6D, 0x4B7E, { 0x9A, 0x10, 0x7E, 0x51, 0xA1, 0xC2, 0xD3, 0x02 } };
static GUID RS_FILTER_CONNECT_V4 =
    { 0x5F2E4A83, 0x3C6D, 0x4B7E, { 0x9A, 0x10, 0x7E, 0x51, 0xA1, 0xC2, 0xD3, 0x03 } };
static GUID RS_FILTER_CONNECT_V6 =
    { 0x5F2E4A84, 0x3C6D, 0x4B7E, { 0x9A, 0x10, 0x7E, 0x51, 0xA1, 0xC2, 0xD3, 0x04 } };
/* 子层键：过滤器必须挂在已存在的子层上——FwpmFilterAdd0 对不存在的
 * subLayerKey 直接拒绝（引擎无「默认子层」兜底），NetStart 在加
 * 过滤器前 FwpmSubLayerAdd0 落子层（官方样例 msnmntr/inspect 同构）。 */
static GUID RS_SUBLAYER_NET =
    { 0x5F2E4A85, 0x3C6D, 0x4B7E, { 0x9A, 0x10, 0x7E, 0x51, 0xA1, 0xC2, 0xD3, 0x05 } };

/* 再授权去重窗口（毫秒）：同一 (进程,目标) 在该窗口内已挂起/已问过，
 * 重授权 classify 即时放行（见文件头注「再授权旁路」）。取值对齐
 * KCommAsk 缺省超时——窗口内初次询问必有结论（回执或超时回落），
 * 窗口外再按无命中重走。 */
#define RS_NET_REASK_WINDOW_MS 21000u

/* 去重表容量：固定槽位（非分页预分配）；槽满退化为不去重——
 * 重授权重问是性能损失不是正确性缺陷（安全方向收敛）。 */
#define RS_NET_INFLIGHT_MAX 64u

/* ------------------------------------------------------------------ */
/* 挂起上下文：一次待决联网访问的全部履行状态。                           */
/*   非分页单次分配；单所有者模型（见 RsNetPendFree 头注——所有权          */
/*   classify → 工作线程单线传递，无引用计数）。trackEntry 挂在在途链    */
/*   （排空计数语义），workEntry 挂在工作队列（FIFO 履行序）——两链      */
/*   分立，一节点一轨。                                                 */
/* ------------------------------------------------------------------ */
typedef struct RS_NET_PEND {
    LIST_ENTRY  trackEntry;         /* 在途链（NetStop 排空遍历面） */
    LIST_ENTRY  workEntry;          /* 工作队列链（线程摘取面） */
    HANDLE      completionContext;  /* FwpsPendOperation0 出参 */
    UINT64      flowId;             /* classify 的 flowContext，记录备查 */
    UINT16      layerId;            /* 运行时层 ID（v4/v6） */
    RS_U64      serial;             /* 待决序号（规则 serial 低位） */
    RS_U32      processId;
    USHORT      remotePort;         /* 主机序；入 RS_KERNEL_ASK.access */
    WCHAR       process[RS_PROCESS_MAX];
    WCHAR       target[RS_TARGET_MAX];
} RS_NET_PEND;

/* ------------------------------------------------------------------ */
/* 在途链/去重链分立：挂起上下文（RS_NET_PEND，trackEntry 面）与去重     */
/* 条目（RS_NET_INFLIGHT：进程+目标+时刻+结论）各一链，共一把自旋锁。    */
/* 去重条目独立小结构，不嵌入 PEND——PEND 生命周期随完成而终结，          */
/* 去重窗口要覆盖「完成之后」的再授权间隙。                              */
/* ------------------------------------------------------------------ */
typedef struct RS_NET_INFLIGHT {
    LIST_ENTRY  listEntry;
    WCHAR       process[RS_PROCESS_MAX];
    WCHAR       target[RS_TARGET_MAX];
    UINT64      stamp100ns;         /* KeQueryInterruptTime 取样 */
    RS_U32      outcome;            /* RS_ACTION_ALLOW / RS_ACTION_BLOCK */
} RS_NET_INFLIGHT;

static LIST_ENTRY  gNetPendList;       /* RS_NET_PEND 挂起上下文链 */
static LIST_ENTRY  gNetInflightList;   /* RS_NET_INFLIGHT 去重链 */
static KSPIN_LOCK  gNetLock;           /* 两链共锁（临界区全部 O(1)/短环） */
static volatile LONG gNetPendCount;    /* 在途挂起数（引用计数语义见 NetStop） */
static KEVENT      gNetDrainEvent;     /* 在途归零时置位（NotificationEvent） */
static volatile LONG gNetStopping;     /* 卸载序 flag：置一后 classify 不再新挂起 */
static BOOLEAN     gNetInitialized;    /* NetStart 头部初始化完成位——
                                        * NetStop 幂等语义的总闸：
                                        * 未初始化时空转直返 */

static HANDLE      gNetEngineHandle;   /* FwpmEngineOpen0 会话 */
static UINT32      gNetCalloutIdV4;    /* FwpsCalloutRegister1 运行时 ID */
static UINT32      gNetCalloutIdV6;
static BOOLEAN     gNetCalloutRegisteredV4;
static BOOLEAN     gNetCalloutRegisteredV6;
static BOOLEAN     gNetCalloutAddedV4; /* FwpmCalloutAdd0 成功位 */
static BOOLEAN     gNetCalloutAddedV6;
static BOOLEAN     gNetSublayerAdded;  /* FwpmSubLayerAdd0 成功位 */
static BOOLEAN     gNetFilterAddedV4;  /* FwpmFilterAdd0 成功位 */
static BOOLEAN     gNetFilterAddedV6;
static BOOLEAN     gNetEngineOpen;

static PVOID       gNetWorkerThread;   /* 专用工作线程对象引用（PETHREAD） */
static KEVENT      gNetWorkEvent;      /* 有挂起待履行（SynchronizationEvent） */
static KEVENT      gNetExitEvent;      /* 卸载令线程退出（NotificationEvent） */
static LIST_ENTRY  gNetWorkQueue;      /* 待履行挂起上下文队列（FIFO） */
static PDEVICE_OBJECT gNetDeviceObject; /* WFP 注册锚：自建无名控制设备对象 */

static volatile LONG64 gNetAskSerial;  /* 待决序号（net 面独立序号空间） */

/* 内核自落规则 serial 标记位（与 FileOps.c 同位同义——服务是序号
 * 唯一权威，内核自落规则高位隔离防误删） */
#define RS_KRULE_LOCAL_FLAG 0x8000000000000000ULL

/* ------------------------------------------------------------------ */
/* 小工具：宽串相等（忽略大小写，ASCII 折叠——目标串是 IP 字面量全在      */
/* ASCII 域；进程路径比较与 KRules 同语义）                              */
/* ------------------------------------------------------------------ */
static BOOLEAN
RsNetStrEq (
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
/* 挂起上下文生命周期——单所有者模型（无引用计数）：                       *
 *   所有权沿一条直线单向往下传，任何时刻恰有一方持有：                   *
 *   classify 分配并持有 → RsNetQueuePend 成功即移交给工作线程           *
 *   （投递失败所有权不移交，classify 原地完成挂起并直接释放）→          *
 *   工作线程履行毕（完成挂起 + 两链摘除 + 在途计数归零）后              *
 *   ExFreePoolWithTag 一次释放。在途链/工作队列的链挂是**登记**          *
 *   不是所有权引用，故无需引用计数——attempt 1 曾按「在途份+履行份」      *
 *   双份计数却只释放一次，每个挂起连接泄漏一只 RS_NET_PEND（非分页       *
 *   池泄漏即蓝屏级缺陷），单所有者直释从结构上消掉这个面。               */
static void
RsNetPendFree (
    _In_ RS_NET_PEND *pend
    )
{
    ExFreePoolWithTag(pend, RS_TAG);
}

/* ------------------------------------------------------------------ */
/* 去重面（再授权窗口结论）：同 (进程,目标) 在窗口期内已决 → 返回        */
/*   该次结论（RS_ACTION_ALLOW/BLOCK）；无窗口内结论返回 -1。            */
/*   「本次」语义按连接粒度履行的载体（见文件头注）——一次问一次决，      */
/*   窗口内该连接的全部再授权沿用同一结论，不循环重问。                  */
/*   过期条目在查询/登记遍历顺手摘除（懒回收，无独立清扫器）。           */
/* ------------------------------------------------------------------ */
static LONG
RsNetInflightOutcome (
    _In_ PCWSTR process,
    _In_ PCWSTR target
    )
{
    KIRQL  irql;
    UINT64 now;
    UINT64 window100ns = (UINT64)RS_NET_REASK_WINDOW_MS * 10000ull;
    LIST_ENTRY *entry;
    LONG    outcome = -1;

    now = KeQueryInterruptTime();

    KeAcquireSpinLock(&gNetLock, &irql);
    entry = gNetInflightList.Flink;
    while (entry != &gNetInflightList) {
        RS_NET_INFLIGHT *inf = CONTAINING_RECORD(entry, RS_NET_INFLIGHT, listEntry);
        LIST_ENTRY *next = entry->Flink;

        if (now - inf->stamp100ns > window100ns) {
            /* 窗口过期：摘出释放（懒回收） */
            RemoveEntryList(&inf->listEntry);
            ExFreePoolWithTag(inf, RS_TAG);
        } else if (outcome < 0 &&
                   RsNetStrEq(inf->process, process) &&
                   RsNetStrEq(inf->target, target)) {
            outcome = (LONG)inf->outcome;
        }
        entry = next;
    }
    KeReleaseSpinLock(&gNetLock, irql);

    return outcome;
}

/* 登记一次结论；表满静默放弃登记（退化为不记结论——重授权按缺省
 * 直返，安全方向由 gDefaultAction 收敛，取舍成文） */
static void
RsNetInflightAdd (
    _In_ PCWSTR process,
    _In_ PCWSTR target,
    _In_ RS_U32 outcome
    )
{
    KIRQL  irql;
    ULONG  count = 0;
    LIST_ENTRY *entry;
    RS_NET_INFLIGHT *inf;

    inf = (RS_NET_INFLIGHT *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                             sizeof(RS_NET_INFLIGHT), RS_TAG);
    if (inf == NULL) {
        return;
    }
    RtlStringCchCopyW(inf->process, RS_PROCESS_MAX, process);
    RtlStringCchCopyW(inf->target,  RS_TARGET_MAX,  target);
    inf->stamp100ns = KeQueryInterruptTime();
    inf->outcome    = outcome;

    KeAcquireSpinLock(&gNetLock, &irql);
    for (entry = gNetInflightList.Flink; entry != &gNetInflightList;
         entry = entry->Flink) {
        count++;
    }
    if (count < RS_NET_INFLIGHT_MAX) {
        InsertTailList(&gNetInflightList, &inf->listEntry);
        inf = NULL;
    }
    KeReleaseSpinLock(&gNetLock, irql);

    if (inf != NULL) {
        ExFreePoolWithTag(inf, RS_TAG);   /* 表满放弃 */
    }
}

/* ------------------------------------------------------------------ */
/* IP 字面量手工格式化：RtlIpv4/6AddressToStringW 内核侧 minimum          */
/* supported 是 Windows 8.1（本驱动目标 Windows 10 用户态 API 集，       */
/* 内核态不可用），故按 RFC 5952 推荐形手工铺。全 ASCII 无 locale 面，   */
/* 定长输出无外部库依赖。                                                */
/* ------------------------------------------------------------------ */

/* IPv4 点分十进制：主机序 UINT32 → L"a.b.c.d"。
 * 字节序成文（安全关键——反了管控目标整个错）：引擎递进来的
 * IP_REMOTE_ADDRESS 是**主机序** UINT32，值 0x01020304 即 1.2.3.4
 * （bits31-24 是网络序第一字节）。实证：WFPSampler 注入路径要把该
 * 字段当网络字节串用时先做 htonl() 再拷贝——若字段已是网络序则
 * htonl 是画蛇添足，引擎给主机序才是唯一自洽解。故格式化取字节
 * 31-24/23-16/15-8/7-0 依次即 1.2.3.4 的四段。 */
static ULONG
RsNetFormatIpv4 (
    _In_ ULONG addrHostOrder,
    _Out_writes_(16) PWSTR buf   /* "255.255.255.255" + NUL = 16 宽字符 */
    )
{
    ULONG  n = 0;
    ULONG  octet;
    ULONG  shift;

    for (shift = 24;; shift -= 8) {
        octet = (addrHostOrder >> shift) & 0xFFu;
        if (octet >= 100) {
            buf[n++] = (WCHAR)(L'0' + octet / 100);
            buf[n++] = (WCHAR)(L'0' + (octet / 10) % 10);
            buf[n++] = (WCHAR)(L'0' + octet % 10);
        } else if (octet >= 10) {
            buf[n++] = (WCHAR)(L'0' + octet / 10);
            buf[n++] = (WCHAR)(L'0' + octet % 10);
        } else {
            buf[n++] = (WCHAR)(L'0' + octet);
        }
        if (shift == 0) {
            break;
        }
        buf[n++] = L'.';
    }
    buf[n] = L'\0';
    return n;
}

/* IPv6 RFC 5952 压缩形：16 字节网络序 → L"xxxx::xxxx"（最长零段
 * 双冒号压缩一次，段间小写十六进制无前导零）。手工铺排：
 *   1. 找最长全零 16 位段游程（长度 ≥ 2 才压缩——RFC 5952 §4.2.2）；
 *   2. 逐段输出：压缩位双冒号、其余冒号分隔。 */
static ULONG
RsNetFormatIpv6 (
    _In_reads_bytes_(16) const UCHAR *addrBytes,
    _Out_writes_(40) PWSTR buf   /* 8*4+7+2 压缩上界 + NUL << 40 */
    )
{
    USHORT w[8];
    ULONG  i;
    int    bestStart = -1;
    ULONG  bestLen = 0;
    int    curStart = -1;
    ULONG  curLen = 0;
    ULONG  n = 0;
    static const WCHAR hex[] = L"0123456789abcdef";

    for (i = 0; i < 8; i++) {
        w[i] = (USHORT)((addrBytes[i * 2] << 8) | addrBytes[i * 2 + 1]);
    }

    /* 最长零游程（平手取先——RFC 5952 §4.2.3） */
    for (i = 0; i < 8; i++) {
        if (w[i] == 0) {
            if (curStart < 0) {
                curStart = (int)i;
                curLen = 1;
            } else {
                curLen++;
            }
            if (curLen > bestLen) {
                bestLen = curLen;
                bestStart = curStart;
            }
        } else {
            curStart = -1;
            curLen = 0;
        }
    }
    if (bestLen < 2) {
        bestStart = -1;   /* 游程不足两段不压缩 */
        bestLen = 0;
    }

    for (i = 0; i < 8; i++) {
        ULONG digit;
        BOOLEAN started;

        if (bestStart >= 0 && (int)i == bestStart) {
            /* 压缩位：游程起点的双冒号（首段压缩时首位即 "::"） */
            buf[n++] = L':';
            buf[n++] = L':';
            i += bestLen - 1;
            if (i == 7) {
                break;   /* 压缩到尾——末冒号已铺，串止 */
            }
            continue;
        }
        if (n != 0 && buf[n - 1] != L':') {
            buf[n++] = L':';
        }
        /* 段内小写十六进制无前导零 */
        started = FALSE;
        for (digit = 0; digit < 4; digit++) {
            WCHAR c = hex[(w[i] >> (12 - digit * 4)) & 0xF];

            if (c != L'0' || started || digit == 3) {
                buf[n++] = c;
                started = TRUE;
            }
        }
    }
    if (n == 0) {
        /* 全零地址：游程覆盖全 8 段，循环在压缩位即 break——
         * "::" 已铺两位，n=2；此分支理论不可达，防御保底 */
        buf[n++] = L':';
        buf[n++] = L':';
    }
    buf[n] = L'\0';
    return n;
}

/* 端口十进制（0–65535 最多 5 位） */
static ULONG
RsNetFormatPort (
    _In_ USHORT port,
    _Out_writes_(6) PWSTR buf
    )
{
    WCHAR digits[5];
    ULONG n = 0;
    ULONG i;
    ULONG out = 0;
    USHORT v = port;

    if (v == 0) {
        digits[n++] = L'0';
    } else {
        while (v != 0) {
            digits[n++] = (WCHAR)(L'0' + (v % 10));
            v = (USHORT)(v / 10);
        }
    }
    for (i = 0; i < n; i++) {
        buf[out++] = digits[n - 1 - i];
    }
    buf[out] = L'\0';
    return out;
}

/* ------------------------------------------------------------------ */
/* 目标串拼装：InFixedValues → L"ip:port"。                              */
/*   v4：IP_REMOTE_ADDRESS 是 UINT32 主机序；v6：FWP_BYTE_ARRAY_16       */
/*   网络序 16 字节。端口 UINT16 主机序十进制。                          */
/*   返回 TRUE 时 target NUL 终止、remotePort 主机序。                   */
/* ------------------------------------------------------------------ */
static BOOLEAN
RsNetFormatTarget (
    _In_ const FWPS_INCOMING_VALUES0 *inFixedValues,
    _Out_writes_(RS_TARGET_MAX) PWSTR target,
    _Out_ USHORT *remotePort
    )
{
    const FWPS_INCOMING_VALUE0 *values;
    WCHAR   ipBuf[48];
    WCHAR   portBuf[8];
    USHORT  port;

    values = inFixedValues->incomingValue;

    if (inFixedValues->layerId == FWPS_LAYER_ALE_AUTH_CONNECT_V4) {
        const FWP_VALUE0 *addrV;
        const FWP_VALUE0 *portV;

        /* valueCount 边界防御：引擎契约上 ALE connect 层 IP_REMOTE_PORT
         * 恒在，但索引越界检查零成本——病株路径按目标不可知上行 FALSE */
        if (inFixedValues->valueCount <= FWPS_FIELD_ALE_AUTH_CONNECT_V4_IP_REMOTE_PORT) {
            return FALSE;
        }
        addrV = &values[FWPS_FIELD_ALE_AUTH_CONNECT_V4_IP_REMOTE_ADDRESS].value;
        portV = &values[FWPS_FIELD_ALE_AUTH_CONNECT_V4_IP_REMOTE_PORT].value;

        if (addrV->type != FWP_UINT32) {
            return FALSE;
        }
        RsNetFormatIpv4(addrV->uint32, ipBuf);
        port = (portV->type == FWP_UINT16) ? portV->uint16 : (USHORT)0;
    } else if (inFixedValues->layerId == FWPS_LAYER_ALE_AUTH_CONNECT_V6) {
        const FWP_VALUE0 *addrV;
        const FWP_VALUE0 *portV;

        if (inFixedValues->valueCount <= FWPS_FIELD_ALE_AUTH_CONNECT_V6_IP_REMOTE_PORT) {
            return FALSE;
        }
        addrV = &values[FWPS_FIELD_ALE_AUTH_CONNECT_V6_IP_REMOTE_ADDRESS].value;
        portV = &values[FWPS_FIELD_ALE_AUTH_CONNECT_V6_IP_REMOTE_PORT].value;

        if (addrV->type != FWP_BYTE_ARRAY16_TYPE || addrV->byteArray16 == NULL) {
            return FALSE;
        }
        RsNetFormatIpv6(addrV->byteArray16->byteArray16, ipBuf);
        port = (portV->type == FWP_UINT16) ? portV->uint16 : (USHORT)0;
    } else {
        return FALSE;
    }

    RsNetFormatPort(port, portBuf);

    /* 拼 L"ip:port"——三段长上界 39+1+5+1 = 46 << RS_TARGET_MAX，
     * 容量必足，拼接失败只可能是内部矛盾，按 FALSE 上行 */
    if (!NT_SUCCESS(RtlStringCchCopyW(target, RS_TARGET_MAX, ipBuf))) {
        return FALSE;
    }
    if (!NT_SUCCESS(RtlStringCchCatW(target, RS_TARGET_MAX, L":"))) {
        return FALSE;
    }
    if (!NT_SUCCESS(RtlStringCchCatW(target, RS_TARGET_MAX, portBuf))) {
        return FALSE;
    }

    *remotePort = port;
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* 端口为 0 的补充匹配（issue 明令「未知端口归任意端口匹配尝试」）：      */
/*   目标串末位 ":0" 时，剥离端口段得纯 IP 串再试一次匹配。              */
/*   与契约对位：纯 IP 无端口 = 该 IP 任意端口。两条独立匹配，            */
/*   表序优先在每次 KRulesMatch 内部已保证。                             */
/* ------------------------------------------------------------------ */
static LONG
RsNetMatchTarget (
    _In_ PCWSTR process,
    _In_ PCWSTR target
    )
{
    LONG matched;

    matched = KRulesMatch(RS_KIND_NET, process, target);
    if (matched >= 0) {
        return matched;
    }

    /* ":0" 结尾 → 纯 IP 二次尝试 */
    {
        ULONG len = 0;
        WCHAR bare[RS_TARGET_MAX];

        while (target[len] != L'\0') {
            len++;
        }
        if (len >= 2 && target[len - 1] == L'0' && target[len - 2] == L':' &&
            len - 2 < RS_TARGET_MAX) {
            ULONG i;

            for (i = 0; i < len - 2; i++) {
                bare[i] = target[i];
            }
            bare[len - 2] = L'\0';
            matched = KRulesMatch(RS_KIND_NET, process, bare);
        }
    }

    return matched;
}

/* ------------------------------------------------------------------ */
/* *ALL/*_TARGET 回执 → 常驻规则入表（与 FileOps.c 同例；kind=NET）      */
/* ------------------------------------------------------------------ */
static void
RsNetApplyDecisionRule (
    _In_ RS_U32 decision,
    _In_ RS_U64 askSerial,
    _In_ PCWSTR process,
    _In_ PCWSTR target
    )
{
    RS_U32 action;
    RS_U32 flags;
    WCHAR  ruleProcess[RS_PROCESS_MAX];
    WCHAR  ruleTarget[RS_TARGET_MAX];

    if (!KRuleFromDecision(decision, RS_KIND_NET, process, target,
                           &action, &flags, ruleProcess, ruleTarget)) {
        return;
    }
    (void)KRulesAdd(RS_KRULE_LOCAL_FLAG | askSerial, action, RS_KIND_NET,
                    ruleProcess, ruleTarget, flags);
}

/* ------------------------------------------------------------------ */
/* 工作线程：挂起履行器（PASSIVE_LEVEL——KCommAsk 等待只在这里合法）。      */
/*                                                                      */
/*   队列 FIFO；每取一个上下文：KCommAsk（自带超时）→ 回执处理 →         */
/*   FwpsCompleteOperation0 完成挂起 → 引擎再授权。                      */
/*   退出路径：gNetExitEvent 置位后排空残余队列（仍以缺省动作完成，       */
/*   不丢挂起——挂在半空的 operation 随驱动卸载是引擎级泄漏）。           */
/* ------------------------------------------------------------------ */
static void
RsNetCompletePend (
    _In_ RS_NET_PEND *pend,
    _In_ RS_U32 decision,
    _In_ BOOLEAN asked
    )
{
    RS_U32 finalAction;

    /* *_ALL/*_TARGET 落常驻规则——再授权重判的命中载体 */
    switch (decision) {
    case RS_DEC_ALLOW_ALL:
    case RS_DEC_BLOCK_ALL:
    case RS_DEC_ALLOW_TARGET:
    case RS_DEC_BLOCK_TARGET:
        RsNetApplyDecisionRule(decision, pend->serial,
                               pend->process, pend->target);
        finalAction = (decision == RS_DEC_ALLOW_ALL ||
                       decision == RS_DEC_ALLOW_TARGET)
                      ? RS_ACTION_ALLOW : RS_ACTION_BLOCK;
        break;
    case RS_DEC_ALLOW_ONCE:
        finalAction = RS_ACTION_ALLOW;
        break;
    case RS_DEC_BLOCK_ONCE:
        finalAction = RS_ACTION_BLOCK;
        break;
    default:
        finalAction = (gDefaultAction == RS_ACTION_BLOCK)
                      ? RS_ACTION_BLOCK : RS_ACTION_ALLOW;
        break;
    }

    /* 窗口结论登记必须先于完成挂起——引擎在 FwpsCompleteOperation0
     * 返回前即可触发再授权 classify，结论不在窗口里，再授权按
     * 缺省直返就与本次回执判若两途（用户选「禁止本次」连接却按
     * 缺省 allow 放行）。*_ALL/*_TARGET 的常驻规则也在此之前已落，
     * 两路结论同源同序。 */
    RsNetInflightAdd(pend->process, pend->target, finalAction);

    /* 被弹框的访问入日志（issue #4 明令「被拦与被问 KLogAdd」；action
     * 取本次实际执行的动作——与 file 面同例，含超时/不可达回落折成的
     * 缺省动作；规则命中面在 classify 体内已另行入日志）。 */
    if (asked) {
        KLogAdd(pend->processId, RS_KIND_NET, 0, finalAction,
                pend->process, pend->target);
    }

    /* 完成挂起：引擎触发再授权。FwpsCompleteOperation0 的 NBL 参数
     * NULL：ALE 层挂起不持包——pend 期间引擎已冲刷原始数据，连接由
     * TCP 重传/状态机重建（MSDN：pended packet data is flushed）。 */
    FwpsCompleteOperation0(pend->completionContext, NULL);
}

static VOID
RsNetWorkerThread (
    _In_ PVOID context
    )
{
    KWAIT_BLOCK waitBlocks[2];
    PVOID       waitObjects[2];

    UNREFERENCED_PARAMETER(context);

    waitObjects[0] = &gNetExitEvent;
    waitObjects[1] = &gNetWorkEvent;

    for (;;) {
        NTSTATUS status;

        status = KeWaitForMultipleObjects(2, waitObjects, WaitAny,
                                          Executive, KernelMode, FALSE,
                                          NULL, waitBlocks);
        if (status == STATUS_WAIT_0) {
            break;    /* 退出事件：排空残余在 NetStop 已先行完成 */
        }

        /* 工作事件：逐个摘队列头履行 */
        for (;;) {
            KIRQL irql;
            LIST_ENTRY *entry;
            RS_NET_PEND *pend = NULL;
            RS_KERNEL_ASK *ask;
            RS_U32 decision;
            BOOLEAN asked = FALSE;

            KeAcquireSpinLock(&gNetLock, &irql);
            if (!IsListEmpty(&gNetWorkQueue)) {
                entry = RemoveHeadList(&gNetWorkQueue);
                pend  = CONTAINING_RECORD(entry, RS_NET_PEND, workEntry);
                InitializeListHead(&pend->workEntry);
            }
            KeReleaseSpinLock(&gNetLock, irql);

            if (pend == NULL) {
                break;    /* 队列空，回去等下一轮 */
            }

            /* 构造询问（约 4KB 走非分页池——与 file 面同例） */
            ask = (RS_KERNEL_ASK *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                   sizeof(RS_KERNEL_ASK), RS_TAG);
            if (ask == NULL) {
                decision = (gDefaultAction == RS_ACTION_BLOCK)
                           ? RS_DEC_BLOCK_ONCE : RS_DEC_ALLOW_ONCE;
            } else {
                RtlZeroMemory(ask, sizeof(*ask));
                ask->msgType   = RS_MSG_ASK_NET;
                ask->serial    = pend->serial;
                ask->kind      = RS_KIND_NET;
                ask->op        = 0;
                ask->access    = (RS_U64)pend->remotePort;
                ask->processId = pend->processId;
                RtlStringCchCopyW(ask->process, RS_PROCESS_MAX, pend->process);
                RtlStringCchCopyW(ask->target,  RS_TARGET_MAX,  pend->target);

                decision = KCommAsk(ask);
                ExFreePoolWithTag(ask, RS_TAG);
                asked = TRUE;
            }

            RsNetCompletePend(pend, decision, asked);

            KeAcquireSpinLock(&gNetLock, &irql);
            RemoveEntryList(&pend->trackEntry);
            InitializeListHead(&pend->trackEntry);
            KeReleaseSpinLock(&gNetLock, irql);

            if (InterlockedDecrement(&gNetPendCount) == 0) {
                KeSetEvent(&gNetDrainEvent, IO_NO_INCREMENT, FALSE);
            }
            RsNetPendFree(pend);   /* 单所有者——履行毕一次释放（见头注） */
        }
    }

    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ------------------------------------------------------------------ */
/* 挂起投递（classify 体内，DISPATCH 可达——只挂链表/置事件，零等待）：   */
/*   上下文入在途链（trackEntry）+ 工作队列（workEntry），计数推进后     */
/*   置工作事件。返回 TRUE 即所有权移交工作线程（履行毕单所有者直释）； */
/*   返回 FALSE（卸载序已启动）所有权仍在 classify，由调用方清理。       */
/* ------------------------------------------------------------------ */
static BOOLEAN
RsNetQueuePend (
    _In_ RS_NET_PEND *pend
    )
{
    KIRQL irql;

    KeAcquireSpinLock(&gNetLock, &irql);
    if (gNetStopping != 0) {
        KeReleaseSpinLock(&gNetLock, irql);
        return FALSE;    /* 卸载序已启动：不再新挂起（classify 直返缺省） */
    }
    InsertTailList(&gNetPendList, &pend->trackEntry);
    InterlockedIncrement(&gNetPendCount);
    KeClearEvent(&gNetDrainEvent);
    InsertTailList(&gNetWorkQueue, &pend->workEntry);
    KeReleaseSpinLock(&gNetLock, irql);

    KeSetEvent(&gNetWorkEvent, IO_NO_INCREMENT, FALSE);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* classifyFn（v4/v6 共用）：禁则见文件头注。                            */
/*   全部路径零等待——命中即决在体尾部直写 classifyOut；挂起路径把        */
/*   全部履行移交工作线程。                                              */
/* ------------------------------------------------------------------ */
static VOID NTAPI
RsNetClassify (
    _In_ const FWPS_INCOMING_VALUES0 *inFixedValues,
    _In_ const FWPS_INCOMING_METADATA_VALUES0 *inMetaValues,
    _Inout_opt_ VOID *layerData,
    _In_opt_ const VOID *classifyContext,
    _In_ const FWPS_FILTER1 *filter,
    _In_ UINT64 flowContext,
    _Inout_ FWPS_CLASSIFY_OUT0 *classifyOut
    )
{
    ULONG   processId;
    WCHAR   process[RS_PROCESS_MAX];
    WCHAR   target[RS_TARGET_MAX];
    USHORT  remotePort = 0;
    LONG    matched;
    BOOLEAN isReauth;
    const FWP_VALUE0 *flagsV;

    UNREFERENCED_PARAMETER(layerData);
    UNREFERENCED_PARAMETER(classifyContext);
    UNREFERENCED_PARAMETER(filter);

    /* 无权写动作：更高权重过滤器已终局——不掺和（WFP 契约） */
    if ((classifyOut->rights & FWPS_RIGHT_ACTION_WRITE) == 0) {
        return;
    }

    /* 再授权判定：FLAGS 位带 FWP_CONDITION_FLAG_IS_REAUTHORIZE。
     * 重授权 classify 永不挂起（FwpsPendOperation0 对 reauth 也直接
     * 返回 STATUS_FWP_CANNOT_PEND——引擎契约），命中即决、未命中按
     * 去重窗口旁路或缺省动作直返。 */
    isReauth = FALSE;
    if (inFixedValues->layerId == FWPS_LAYER_ALE_AUTH_CONNECT_V4 &&
        inFixedValues->valueCount > FWPS_FIELD_ALE_AUTH_CONNECT_V4_FLAGS) {
        flagsV = &inFixedValues->incomingValue[FWPS_FIELD_ALE_AUTH_CONNECT_V4_FLAGS].value;
        if (flagsV->type == FWP_UINT32 &&
            (flagsV->uint32 & FWP_CONDITION_FLAG_IS_REAUTHORIZE) != 0) {
            isReauth = TRUE;
        }
    } else if (inFixedValues->layerId == FWPS_LAYER_ALE_AUTH_CONNECT_V6 &&
               inFixedValues->valueCount > FWPS_FIELD_ALE_AUTH_CONNECT_V6_FLAGS) {
        flagsV = &inFixedValues->incomingValue[FWPS_FIELD_ALE_AUTH_CONNECT_V6_FLAGS].value;
        if (flagsV->type == FWP_UINT32 &&
            (flagsV->uint32 & FWP_CONDITION_FLAG_IS_REAUTHORIZE) != 0) {
            isReauth = TRUE;
        }
    }

    /* 进程映像：metadataValues->processId → 进程通知表 */
    processId = 0;
    if (FWPS_IS_METADATA_FIELD_PRESENT(inMetaValues, FWPS_METADATA_FIELD_PROCESS_ID)) {
        processId = (ULONG)(inMetaValues->processId & 0xFFFFFFFFu);
    }
    if (!KProcessLookup((HANDLE)(ULONG_PTR)processId, process, RS_PROCESS_MAX)) {
        process[0] = L'\0';
    }

    /* 旁路表先行（与 file 面同例）：系统进程/自家组件的联网不问不拦 */
    if (RsIsSystemBypass(process)) {
        classifyOut->actionType = FWP_ACTION_PERMIT;
        return;
    }

    /* 目标串拼装失败（层外调用/类型病株）——放行不误伤可用性，
     * 与 file 面取名失败同铁则 */
    if (!RsNetFormatTarget(inFixedValues, target, &remotePort)) {
        classifyOut->actionType = FWP_ACTION_PERMIT;
        return;
    }

    matched = RsNetMatchTarget(process, target);
    if (matched == RS_ACTION_ALLOW) {
        classifyOut->actionType = FWP_ACTION_PERMIT;
        return;
    }
    if (matched == RS_ACTION_BLOCK) {
        KLogAdd(processId, RS_KIND_NET, 0, RS_ACTION_BLOCK, process, target);
        classifyOut->actionType = FWP_ACTION_BLOCK;
        classifyOut->rights &= ~FWPS_RIGHT_ACTION_WRITE;
        return;
    }

    /* 再授权 + 无命中：窗口结论直返（一次连接一次决，「本次」语义
     * 按连接粒度履行——防重问雪崩的同时保 BLOCK_ONCE 不被翻案）；
     * 窗口外按缺省动作直返（reauth 不可挂起——引擎契约）。 */
    if (isReauth) {
        LONG outcome = RsNetInflightOutcome(process, target);

        if (outcome == RS_ACTION_ALLOW) {
            classifyOut->actionType = FWP_ACTION_PERMIT;
        } else if (outcome == RS_ACTION_BLOCK) {
            classifyOut->actionType = FWP_ACTION_BLOCK;
            classifyOut->rights &= ~FWPS_RIGHT_ACTION_WRITE;
        } else {
            classifyOut->actionType =
                (gDefaultAction == RS_ACTION_BLOCK) ? FWP_ACTION_BLOCK
                                                    : FWP_ACTION_PERMIT;
        }
        return;
    }

    /* 初判无命中/ask → 异步挂起。completionHandle 缺失（引擎不给
     * 挂起能力的病株路径）或卸载序已启动时直返缺省。 */
    if (!FWPS_IS_METADATA_FIELD_PRESENT(inMetaValues,
                                        FWPS_METADATA_FIELD_COMPLETION_HANDLE) ||
        gNetStopping != 0) {
        classifyOut->actionType =
            (gDefaultAction == RS_ACTION_BLOCK) ? FWP_ACTION_BLOCK
                                                : FWP_ACTION_PERMIT;
        return;
    }

    {
        RS_NET_PEND *pend;
        NTSTATUS    status;

        pend = (RS_NET_PEND *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                              sizeof(RS_NET_PEND), RS_TAG);
        if (pend == NULL) {
            /* 分配失败 = 问不成：与「服务不可达」同语义回落缺省 */
            classifyOut->actionType =
                (gDefaultAction == RS_ACTION_BLOCK) ? FWP_ACTION_BLOCK
                                                    : FWP_ACTION_PERMIT;
            return;
        }
        RtlZeroMemory(pend, sizeof(*pend));
        InitializeListHead(&pend->trackEntry);
        InitializeListHead(&pend->workEntry);
        pend->flowId     = flowContext;
        pend->layerId    = inFixedValues->layerId;
        pend->serial     = (RS_U64)InterlockedIncrement64(&gNetAskSerial);
        pend->processId  = processId;
        pend->remotePort = remotePort;
        RtlStringCchCopyW(pend->process, RS_PROCESS_MAX, process);
        RtlStringCchCopyW(pend->target,  RS_TARGET_MAX,  target);

        status = FwpsPendOperation0(inMetaValues->completionHandle,
                                    &pend->completionContext);
        if (!NT_SUCCESS(status)) {
            ExFreePoolWithTag(pend, RS_TAG);
            classifyOut->actionType =
                (gDefaultAction == RS_ACTION_BLOCK) ? FWP_ACTION_BLOCK
                                                    : FWP_ACTION_PERMIT;
            return;
        }

        if (!RsNetQueuePend(pend)) {
            /* 卸载竞态：pend 已挂但投递不成——立即原地完成
             * （缺省动作直返语义已由 classifyOut 承载：reauth
             * 重判无命中按缺省），引擎侧无泄漏 */
            FwpsCompleteOperation0(pend->completionContext, NULL);
            ExFreePoolWithTag(pend, RS_TAG);
            classifyOut->actionType =
                (gDefaultAction == RS_ACTION_BLOCK) ? FWP_ACTION_BLOCK
                                                    : FWP_ACTION_PERMIT;
            return;
        }

        /* 挂起成立：MSDN 铁则——classifyOut 必须报 BLOCK + ABSORB。
         * 引擎视本 classify 为阻断并吸收；连接生死由 completion
         * 之后的再授权决定（那时常驻规则/窗口结论已落）。 */
        classifyOut->actionType = FWP_ACTION_BLOCK;
        classifyOut->flags |= FWPS_CLASSIFY_OUT_FLAG_ABSORB;
        classifyOut->rights &= ~FWPS_RIGHT_ACTION_WRITE;
        return;
    }
}

/* notifyFn：过滤器增删通知——v1 无 per-filter 上下文，照单全收 */
static NTSTATUS NTAPI
RsNetNotify (
    _In_ FWPS_CALLOUT_NOTIFY_TYPE notifyType,
    _In_ const GUID *filterKey,
    _Inout_ FWPS_FILTER1 *filter
    )
{
    UNREFERENCED_PARAMETER(notifyType);
    UNREFERENCED_PARAMETER(filterKey);
    UNREFERENCED_PARAMETER(filter);
    return STATUS_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* NetStart：控制设备对象（WFP 注册锚）→ 工作线程 → 引擎会话 →          */
/* callout 注册（v4/v6 各一）→ FwpmCalloutAdd0（把 callout 对象加进     */
/* 引擎，层绑定在 applicableLayer）→ FwpmSubLayerAdd0（子层，见 GUID    */
/* 块头注：过滤器必须挂在已存在的子层上）→ FwpmFilterAdd0 两个过滤器   */
/* 指向 callout。                                                       */
/*                                                                      */
/* 设备对象成文：FwpsCalloutRegister1 需要「调用方驱动创建的设备        */
/* 对象」作注册锚（引擎在锚对象上持引用——锚在则 callout 可解注册，      */
/* 锚亡而 callout 未解注册是引擎级悬垂）。minifilter 体系不为本驱动      */
/* 另立设备对象，故按 WFP callout 驱动的通行做法（MSDN WFPSampler      */
/* 同例）IoCreateDevice 一只无名控制设备对象：无命名接口无 IO 面，      */
/* 纯作注册锚，NetStop 最后回收。                                        */
/*                                                                      */
/* 次序成文：先注册（FwpsCalloutRegister1）再添加（FwpmCalloutAdd0）     */
/* 再子层再过滤器——MSDN 明序。filter 引用未注册的 callout 时按 BLOCK    */
/* 处理（fail-closed 但语义混沌），注册先行保证过滤器一生效就是真判定； */
/* 子层先行同理——引擎拒挂不存在子层的过滤器。                           */
/* 工作线程在注册前起——callout 一注册即可能被调，线程必须在之前就绪。    */
/* 任一步失败按逆序清掉已完成的步（fail_drain 排空在途挂起后才许解注册 */
/* callout——启动失败不豁免卸载安全铁律，理由见该标头注）。              */
/* ------------------------------------------------------------------ */
NTSTATUS
NetStart (
    _In_ PDRIVER_OBJECT driverObject
    )
{
    NTSTATUS      status;
    FWPS_CALLOUT1 callout;
    FWPM_CALLOUT0 mcallout;
    FWPM_SUBLAYER0 msublayer;
    FWPM_FILTER0  mfilter;
    OBJECT_ATTRIBUTES oa;
    HANDLE        threadHandle = NULL;

    InitializeListHead(&gNetPendList);
    InitializeListHead(&gNetInflightList);
    InitializeListHead(&gNetWorkQueue);
    KeInitializeSpinLock(&gNetLock);
    KeInitializeEvent(&gNetDrainEvent, NotificationEvent, TRUE);  /* 零在途即置位 */
    KeInitializeEvent(&gNetWorkEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&gNetExitEvent, NotificationEvent, FALSE);
    gNetPendCount = 0;
    gNetStopping  = 0;
    gNetAskSerial = 0;
    gNetWorkerThread = NULL;
    gNetEngineOpen = FALSE;
    gNetCalloutRegisteredV4 = FALSE;
    gNetCalloutRegisteredV6 = FALSE;
    gNetCalloutAddedV4 = FALSE;
    gNetCalloutAddedV6 = FALSE;
    gNetSublayerAdded = FALSE;
    gNetFilterAddedV4 = FALSE;
    gNetFilterAddedV6 = FALSE;
    gNetInitialized = TRUE;   /* 总闸最后落——此后 NetStop 对半启动态
                               * 按各位幂等清理（失败回滚已清过的位
                               * 是 FALSE 空转） */
    gNetDeviceObject = NULL;

    /* 控制设备对象：FwpsCalloutRegister1 的注册锚（见函数头注）。
     * 无名 = 无用户态可触的 IO 接口面；纯内核锚点。 */
    status = IoCreateDevice(driverObject, 0, NULL,
                            FILE_DEVICE_NETWORK, 0, FALSE,
                            &gNetDeviceObject);
    if (!NT_SUCCESS(status)) {
        return status;
    }

    /* 工作线程在注册前：callout 注册后即活，履行器必须先就位 */
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    status = PsCreateSystemThread(&threadHandle, THREAD_ALL_ACCESS, &oa,
                                  NULL, NULL, RsNetWorkerThread, NULL);
    if (!NT_SUCCESS(status)) {
        goto fail_device;
    }
    /* 句柄转对象引用存全局——卸载时 KeWaitForSingleObject 等线程真退出
     * 后再 ObDereferenceObject 收编；直接用句柄等待在句柄关闭后是
     * 悬垂引用，故线程对象持引用计数法 */
    {
        PVOID threadObj = NULL;

        status = ObReferenceObjectByHandle(threadHandle, THREAD_ALL_ACCESS,
                                           NULL, KernelMode, &threadObj, NULL);
        ZwClose(threadHandle);
        if (!NT_SUCCESS(status)) {
            /* 引用取不成：线程本体仍在跑——置退出事件促其自终，
             * 句柄已关无等待面；线程自终后系统自行收编。
             * 本失败按构建期不可能发生处理（对象管理器对刚建的
             * 线程句柄取引用是恒成立路径），但仍按错误分支完整
             * 清理上滚。 */
            KeSetEvent(&gNetExitEvent, IO_NO_INCREMENT, FALSE);
            goto fail_device;
        }
        gNetWorkerThread = threadObj;
    }

    status = FwpmEngineOpen0(NULL, RPC_C_AUTHN_WINNT, NULL, NULL,
                             &gNetEngineHandle);
    if (!NT_SUCCESS(status)) {
        goto fail_drain;
    }
    gNetEngineOpen = TRUE;

    /* ---- v4 callout 注册 + 添加 ---- */
    RtlZeroMemory(&callout, sizeof(callout));
    callout.calloutKey  = RS_CALLOUT_CONNECT_V4;
    callout.flags       = 0;
    callout.classifyFn  = RsNetClassify;
    callout.notifyFn    = RsNetNotify;
    callout.flowDeleteFn = NULL;
    status = FwpsCalloutRegister1(gNetDeviceObject, &callout, &gNetCalloutIdV4);
    if (!NT_SUCCESS(status)) {
        goto fail_drain;
    }
    gNetCalloutRegisteredV4 = TRUE;

    RtlZeroMemory(&mcallout, sizeof(mcallout));
    mcallout.calloutKey      = RS_CALLOUT_CONNECT_V4;
    mcallout.displayData.name = L"RingSeal Connect V4";
    mcallout.displayData.description = L"RingSeal per-process outbound connect control (IPv4)";
    mcallout.applicableLayer = FWPM_LAYER_ALE_AUTH_CONNECT_V4;
    status = FwpmCalloutAdd0(gNetEngineHandle, &mcallout, NULL, NULL);
    if (!NT_SUCCESS(status)) {
        goto fail_drain;
    }
    gNetCalloutAddedV4 = TRUE;

    /* ---- v6 callout 注册 + 添加 ---- */
    RtlZeroMemory(&callout, sizeof(callout));
    callout.calloutKey  = RS_CALLOUT_CONNECT_V6;
    callout.flags       = 0;
    callout.classifyFn  = RsNetClassify;
    callout.notifyFn    = RsNetNotify;
    callout.flowDeleteFn = NULL;
    status = FwpsCalloutRegister1(gNetDeviceObject, &callout, &gNetCalloutIdV6);
    if (!NT_SUCCESS(status)) {
        goto fail_drain;
    }
    gNetCalloutRegisteredV6 = TRUE;

    RtlZeroMemory(&mcallout, sizeof(mcallout));
    mcallout.calloutKey      = RS_CALLOUT_CONNECT_V6;
    mcallout.displayData.name = L"RingSeal Connect V6";
    mcallout.displayData.description = L"RingSeal per-process outbound connect control (IPv6)";
    mcallout.applicableLayer = FWPM_LAYER_ALE_AUTH_CONNECT_V6;
    status = FwpmCalloutAdd0(gNetEngineHandle, &mcallout, NULL, NULL);
    if (!NT_SUCCESS(status)) {
        goto fail_drain;
    }
    gNetCalloutAddedV6 = TRUE;

    /* ---- 子层：过滤器必须挂在已存在的子层上（引擎对不存在的
     * subLayerKey 拒加过滤器、无默认子层兜底——见 GUID 块头注）。
     * 加在过滤器之前、callout 之后（子层是纯管理面对象，不依赖
     * callout 注册位；过滤器引用它所以它必须先行）。weight 取 0：
     * 子层 weight 只参与「无过滤器命中时的缺省动作仲裁」，本面
     * 过滤器空条件恒命中、判定永远由 callout 给出，不走缺省面。 ---- */
    RtlZeroMemory(&msublayer, sizeof(msublayer));
    msublayer.subLayerKey = RS_SUBLAYER_NET;
    msublayer.displayData.name = L"RingSeal Net Sublayer";
    msublayer.displayData.description = L"RingSeal outbound connect control sublayer";
    msublayer.weight = 0;
    status = FwpmSubLayerAdd0(gNetEngineHandle, &msublayer, NULL);
    if (!NT_SUCCESS(status)) {
        goto fail_drain;
    }
    gNetSublayerAdded = TRUE;

    /* ---- 过滤器：v4/v6 各一，CALLOUT_TERMINATING 指向自家 callout，
     * 空条件（全部连接）、auto-weight、动态对象（会话关闭即消失，
     * 重启不残留——管控面由服务按规则表重建，非过滤器持久层） ---- */
    RtlZeroMemory(&mfilter, sizeof(mfilter));
    mfilter.filterKey           = RS_FILTER_CONNECT_V4;
    mfilter.layerKey            = FWPM_LAYER_ALE_AUTH_CONNECT_V4;
    mfilter.subLayerKey         = RS_SUBLAYER_NET;
    mfilter.displayData.name    = L"RingSeal Connect Filter V4";
    mfilter.displayData.description = L"Route outbound IPv4 connects through RingSeal callout";
    mfilter.action.type         = FWP_ACTION_CALLOUT_TERMINATING;
    mfilter.action.calloutKey   = RS_CALLOUT_CONNECT_V4;
    mfilter.weight.type         = FWP_EMPTY;   /* auto-weight */
    mfilter.numFilterConditions = 0;
    status = FwpmFilterAdd0(gNetEngineHandle, &mfilter, NULL, NULL);
    if (!NT_SUCCESS(status)) {
        goto fail_sublayer;   /* V4 过滤器未建成；子层已建成须先于
                               * callout 面清理（逆序），落 fail_sublayer */
    }
    gNetFilterAddedV4 = TRUE;

    RtlZeroMemory(&mfilter, sizeof(mfilter));
    mfilter.filterKey           = RS_FILTER_CONNECT_V6;
    mfilter.layerKey            = FWPM_LAYER_ALE_AUTH_CONNECT_V6;
    mfilter.subLayerKey         = RS_SUBLAYER_NET;
    mfilter.displayData.name    = L"RingSeal Connect Filter V6";
    mfilter.displayData.description = L"Route outbound IPv6 connects through RingSeal callout";
    mfilter.action.type         = FWP_ACTION_CALLOUT_TERMINATING;
    mfilter.action.calloutKey   = RS_CALLOUT_CONNECT_V6;
    mfilter.weight.type         = FWP_EMPTY;
    mfilter.numFilterConditions = 0;
    status = FwpmFilterAdd0(gNetEngineHandle, &mfilter, NULL, NULL);
    if (!NT_SUCCESS(status)) {
        goto fail_filter_v4;
    }
    gNetFilterAddedV6 = TRUE;

    return STATUS_SUCCESS;

    /* ---- 启动失败回滚（逆序）。失败点的对象还没建——goto 落位
     * 保证只清已建成的步。goto 标签只设在确有失败分支跳入的位
     * （fail_filter_v4/fail_sublayer/fail_drain/fail_device）；中部
     * 各失败点统一落 fail_drain，callout/引擎面各步无跳入分支、
     * 纯靠 BOOLEAN 闸沿下穿序幂等清理——无 goto 目标的标签在
     * /W4+/WX 下即 C4102，不设。fail_drain 钉在 callout 面清理
     * 之前——排空先于解注册，见该标头注。 ---- */
fail_filter_v4:
    if (gNetFilterAddedV4) {
        (void)FwpmFilterDeleteByKey0(gNetEngineHandle, &RS_FILTER_CONNECT_V4);
        gNetFilterAddedV4 = FALSE;
    }
fail_sublayer:
    if (gNetSublayerAdded) {
        /* 子层此刻已无过滤器引用（上方各步已删净）——删子层合法 */
        (void)FwpmSubLayerDeleteByKey0(gNetEngineHandle, &RS_SUBLAYER_NET);
        gNetSublayerAdded = FALSE;
    }
fail_drain:
    /* 排空 + 撤工作线程——**必须先于 callout 解注册**（与 NetStop 同
     * 序同因，理由见 NetStop 头注）：失败点若落在首个过滤器已添加
     * 之后，可能有 classify 已挂起在途（连接流入与后续步失败之间的
     * 窗口）；引擎握着 pended operation 对 callout 的引用，在途完成
     * 前解注册，完成面落进已卸代码即蓝屏。此刻过滤器已删净（上方
     * 各步）——classify 源头已断，排空必收敛。失败点在过滤器添加
     * 之前时零在途，drain 事件初始即置位，等待零成本直过；此时
     * KComm 尚未建立（KCommInit 在 NetStart 之后），在途履行只会走
     * 缺省回落、必速决，无卡等。中部各失败点统一落此标：下方 callout
     * 面/引擎面的清理由各自 BOOLEAN 闸守，先排空再依次下穿，次序
     * 不因失败点不同而变形。 */
    if (gNetWorkerThread != NULL) {
        InterlockedExchange(&gNetStopping, 1);
        (void)KeWaitForSingleObject(&gNetDrainEvent, Executive, KernelMode,
                                    FALSE, NULL);
        KeSetEvent(&gNetExitEvent, IO_NO_INCREMENT, FALSE);
        (void)KeWaitForSingleObject(gNetWorkerThread, Executive, KernelMode,
                                    FALSE, NULL);
        ObDereferenceObject(gNetWorkerThread);
        gNetWorkerThread = NULL;
    }
    if (gNetCalloutAddedV6) {
        (void)FwpmCalloutDeleteByKey0(gNetEngineHandle, &RS_CALLOUT_CONNECT_V6);
        gNetCalloutAddedV6 = FALSE;
    }
    if (gNetCalloutRegisteredV6) {
        (void)FwpsCalloutUnregisterById0(gNetCalloutIdV6);
        gNetCalloutRegisteredV6 = FALSE;
    }
    if (gNetCalloutAddedV4) {
        (void)FwpmCalloutDeleteByKey0(gNetEngineHandle, &RS_CALLOUT_CONNECT_V4);
        gNetCalloutAddedV4 = FALSE;
    }
    if (gNetCalloutRegisteredV4) {
        (void)FwpsCalloutUnregisterById0(gNetCalloutIdV4);
        gNetCalloutRegisteredV4 = FALSE;
    }
    if (gNetEngineOpen) {
        (void)FwpmEngineClose0(gNetEngineHandle);
        gNetEngineOpen = FALSE;
    }
fail_device:
    if (gNetDeviceObject != NULL) {
        IoDeleteDevice(gNetDeviceObject);
        gNetDeviceObject = NULL;
    }
    return status;
}

/* ------------------------------------------------------------------ */
/* NetStop — 卸载排空路径（review 必查点；次序为什么是那个次序，成文）： */
/*                                                                      */
/*   1. gNetStopping 置一：classify 不再新挂起（新连接直返缺省动作）。   */
/*      必须最先——否则排空永远追不上新流入，事件永不置位。               */
/*   2. 删过滤器（v6/v4）：过滤器消失即不再有新 classify 流入本          */
/*      callout。先停源头，再排存量——先排存量会永远排不干。              */
/*   3. 排空在途挂起：等 gNetDrainEvent（在途计数归零置位）。工作        */
/*      线程在此期间正常履行——每个上下文完成 FwpsCompleteOperation0      */
/*      才计数归零，引擎侧无半空 operation。                             */
/*      **这一步必须先于 callout 解注册**：引擎握着 pended operation    */
/*      对本 callout 的引用，完成回调要落进 callout 的代码路径；         */
/*      在途完成前解注册/卸载，完成面落进已卸代码即蓝屏。                */
/*   4. 工作线程退出：在途已空、队列已空，置退出事件等线程真退出。       */
/*      线程对象引用收编。                                               */
/*   5. FwpsCalloutUnregisterById0（v4/v6）：此刻无任何在途引用，        */
/*      解注册干净返回。                                                 */
/*   6. FwpmCalloutDeleteByKey0 + 子层删除 + 引擎会话关闭：管理面       */
/*      对象逆序回收（callout 对象 → 子层 → 会话最后关——会话关闭会       */
/*      连带清掉本会话残留的动态对象，但显式删除让失败面可见；子层        */
/*      必须在过滤器全删之后删——引擎拒删仍被过滤器引用的子层，过滤器    */
/*      在第 2 步已删净，此刻删合法）。                                 */
/*   7. 控制设备对象删除：锚的回收必须在 callout 解注册之后              */
/*      （引擎在锚上持引用语义随注册面存续），逆之则引擎持悬垂锚。       */
/*   8. 去重链表清空（纯内存面）。                                       */
/*                                                                      */
/*   任何一步失败不跳过后续——卸载路径不把半清理状态留给内核。            */
/* ------------------------------------------------------------------ */
/* WFP 注册锚设备对象的只读取用（issue #27：KTraffic 复用同锚注册
 * 六只 callout——锚生命周期归 NetOps，KTraffic 不自建不销毁；取用
 * 面只在 RingSeal.c 启动序 NetStart 之后调用，锚必然在位）。 */
PDEVICE_OBJECT
NetGetDeviceObject (
    void
    )
{
    return gNetDeviceObject;
}

void
NetStop (
    void
    )
{
    KIRQL irql;

    /* 幂等总闸：NetStart 未走到/头部初始化未完成时直返——
     * 各对象位（FALSE/NULL 初值）虽已幂等安全，但事件/自旋锁/
     * 链表头未经初始化即触碰是未定行为，闸在初始化完成位上。 */
    if (!gNetInitialized) {
        return;
    }

    /* 1. 停新挂起 */
    InterlockedExchange(&gNetStopping, 1);

    /* 2. 删过滤器（先停 classify 源头） */
    if (gNetEngineOpen) {
        if (gNetFilterAddedV6) {
            (void)FwpmFilterDeleteByKey0(gNetEngineHandle, &RS_FILTER_CONNECT_V6);
            gNetFilterAddedV6 = FALSE;
        }
        if (gNetFilterAddedV4) {
            (void)FwpmFilterDeleteByKey0(gNetEngineHandle, &RS_FILTER_CONNECT_V4);
            gNetFilterAddedV4 = FALSE;
        }
    }

    /* 3. 排空在途挂起（在途计数归零 → 事件置位；工作线程正常履行中） */
    if (gNetWorkerThread != NULL) {
        (void)KeWaitForSingleObject(&gNetDrainEvent, Executive, KernelMode,
                                    FALSE, NULL);
    }

    /* 4. 工作线程退出 */
    if (gNetWorkerThread != NULL) {
        KeSetEvent(&gNetExitEvent, IO_NO_INCREMENT, FALSE);
        (void)KeWaitForSingleObject(gNetWorkerThread, Executive, KernelMode,
                                    FALSE, NULL);
        ObDereferenceObject(gNetWorkerThread);
        gNetWorkerThread = NULL;
    }

    /* 5. 解注册 callout（此刻零在途） */
    if (gNetCalloutRegisteredV6) {
        (void)FwpsCalloutUnregisterById0(gNetCalloutIdV6);
        gNetCalloutRegisteredV6 = FALSE;
    }
    if (gNetCalloutRegisteredV4) {
        (void)FwpsCalloutUnregisterById0(gNetCalloutIdV4);
        gNetCalloutRegisteredV4 = FALSE;
    }

    /* 6. 删 callout 对象 + 删子层 + 关引擎会话 */
    if (gNetEngineOpen) {
        if (gNetCalloutAddedV6) {
            (void)FwpmCalloutDeleteByKey0(gNetEngineHandle, &RS_CALLOUT_CONNECT_V6);
            gNetCalloutAddedV6 = FALSE;
        }
        if (gNetCalloutAddedV4) {
            (void)FwpmCalloutDeleteByKey0(gNetEngineHandle, &RS_CALLOUT_CONNECT_V4);
            gNetCalloutAddedV4 = FALSE;
        }
        if (gNetSublayerAdded) {
            (void)FwpmSubLayerDeleteByKey0(gNetEngineHandle, &RS_SUBLAYER_NET);
            gNetSublayerAdded = FALSE;
        }
        (void)FwpmEngineClose0(gNetEngineHandle);
        gNetEngineOpen = FALSE;
    }

    /* 7. 删控制设备对象：callout 已全部解注册、引擎在锚上的引用
     * 语义随注册面终结——锚回收必须在解注册之后，逆之则引擎
     * 持悬垂锚。*/
    if (gNetDeviceObject != NULL) {
        IoDeleteDevice(gNetDeviceObject);
        gNetDeviceObject = NULL;
    }

    /* 8. 去重链表清空（懒回收的残余一次清） */
    KeAcquireSpinLock(&gNetLock, &irql);
    while (!IsListEmpty(&gNetInflightList)) {
        LIST_ENTRY *entry = RemoveHeadList(&gNetInflightList);
        RS_NET_INFLIGHT *inf = CONTAINING_RECORD(entry, RS_NET_INFLIGHT, listEntry);

        ExFreePoolWithTag(inf, RS_TAG);
    }
    KeReleaseSpinLock(&gNetLock, irql);
}
