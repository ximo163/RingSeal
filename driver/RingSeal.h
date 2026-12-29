/*
 * RingSeal.h — RingSeal.sys 内部声明中心。
 *
 * 模块前缀约定（CLAUDE.md）：内核态 K（KProcess/KRules/KLog/KComm），
 * 用户态 Rs。driver/ 内四个模块的外部接口全部在此头声明，实现各归其 .c。
 *
 * 内核铁律（CLAUDE.md 与 issue #2 共用，违反即 review 驳回）：
 *   - 禁 CRT（内存 RtlCopyMemory/RtlZeroMemory，字符串 RtlStringCch*，
 *     分配 ExAllocatePool2 非分页 + 池标签 RS_TAG）；禁浮点；
 *   - DISPATCH_LEVEL 可达路径禁可分页内存与等待——本驱动对象全部
 *     非分页 + 只进 INIT/PAGE 段的代码在 IRQL 已平路径运行，各模块
 *     不提供带 PAGE 段注解的运行期例程；
 *   - 每条错误分支必须有清理（分配有释放、注册有解注册）。
 */

#ifndef RS_RINGSEAL_H
#define RS_RINGSEAL_H

#include <fltKernel.h>
#include <ntstrsafe.h>

#define RS_KERNEL 1
#include "RsProto.h"

/* 池标签（ExAllocatePool2 统一使用）：'SRnl' 小端即 "lnRS" 字节序 */
#define RS_TAG 'lnRS'

/* 规则走线单批解析所需的最小输入字节数：
 * 单条 RS_WIRE_RULE 的大小 * 条数上界 RS_WIRE_RULES_MAX 之外的
 * 任何输入都按整批 RS_WIRE_RULE 数组布局解释（见 KComm.c）。 */

/* ------------------------------------------------------------------ */
/* 运行期可配参数（RingSeal.c 在 DriverEntry 里从注册表                 */
/* Parameters\ 子键读出；键缺失用缺省，不算错误）                        */
/* ------------------------------------------------------------------ */
extern ULONG  gAskTimeoutMs;   /* KCommAsk 等待服务回执的毫秒数，缺省 20000 */
extern RS_U32 gDefaultAction;  /* 服务不可达/超时时的缺省动作，缺省 RS_ACTION_ALLOW */

/* 统计计数（互锁自增；清零只发生在驱动卸载——统计面是只增的，
 * RULES_STATS 的应答体把四项按快照读出，不要求原子一致） */
typedef struct RS_STATS {
    volatile LONG64 fileAsks;
    volatile LONG64 fileBlocked;
    volatile LONG64 netAsks;
    volatile LONG64 netBlocked;
} RS_STATS;

extern RS_STATS gStats;

/* ------------------------------------------------------------------ */
/* KProcess — 进程映像路径表 + 系统旁路名单                             */
/*                                                                      */
/* PsSetCreateProcessNotifyRoutineEx 回调：进程创建时抄录映像全路径，   */
/* 退出时摘除。查询接口 KProcessLookup 把路径拷进调用方缓冲（缓冲       */
/* 属于调用线程，拷完即脱离表的自旋锁——「线程内立即使用」不落共享内存）。*/
/* ------------------------------------------------------------------ */

/* 注册/解注册进程通知回调（解注册对未注册状态调用安全，幂等） */
NTSTATUS KProcessInit(void);
void    KProcessUninit(void);

/* 按 PID 查映像全路径；命中拷入 buf（NUL 终止）返回 TRUE，
 * 未命中/缓冲不足返回 FALSE（buf 清零保证不读脏）。 */
BOOLEAN KProcessLookup(_In_ HANDLE processId,
                       _Out_writes_(bufChars) PWSTR buf,
                       _In_ ULONG bufChars);

/* 按 PID 查映像全路径 + 发起链一次原子快照（issue #27——流量统计面
 * R1 流上下文在流建立 classify 里取它；拷贝在锁内完成，出锁后调用方
 * 独占快照）。chain 是调用方提供的 RS_KCHAIN_MAX×RS_PROCESS_MAX 宽串
 * 数组（NULL 则只回 chainLen）；*chainLen 实考层数 ≤ RS_KCHAIN_MAX。
 * 返回域与 KProcessLookup 同（命中 TRUE；链不随未命中出）。 */
BOOLEAN KProcessLookupWithChain(_In_ HANDLE processId,
                                _Out_writes_(bufChars) PWSTR buf,
                                _In_ ULONG bufChars,
                                _Out_writes_(RS_KCHAIN_MAX) WCHAR (*chain)[RS_PROCESS_MAX],
                                _Out_ ULONG *chainLen);

/* 系统进程与自家组件旁路名单（防自锁/死锁）：命中者一切访问直接放行，
 * 不问规则不问服务。匹配对象为映像路径的最后一段（映像名），忽略大小写。 */
BOOLEAN RsIsSystemBypass(_In_ PCWSTR imagePath);

/* ------------------------------------------------------------------ */
/* KRules — 内核规则表：链表 + KSPIN_LOCK                               */
/*                                                                      */
/* 匹配语义与 common/RsRules.c 逐字一致（tests/test_match.c 是活文档）：*/
/*   进程整串忽略大小写；目标按 flags（PREFIX 前缀 / WILDCARD "*" 通配 */
/*   /默认整串）；kind 隔离；表内次序即优先级，首条命中即返回；无命中  */
/*   返回 -1。                                                          */
/* ------------------------------------------------------------------ */

void KRulesInit(void);
void KRulesUninit(void);

/* 追加到表尾；serial 由服务侧带（不校验唯一性——服务是序号的唯一权威）。
 * 表满 RS_RULE_MAX / 串超容量 / 非法 flags 返回 FALSE。
 * 分配失败同样返回 FALSE（调用方按失败处理即可，内核不因规则入表失败
 * 而 fail 整个驱动加载）。 */
BOOLEAN KRulesAdd(_In_ RS_U64 serial, _In_ RS_U32 action, _In_ RS_U32 kind,
                  _In_ PCWSTR process, _In_ PCWSTR target, _In_ RS_U32 flags);

/* 按 serial 删除；找不到返回 FALSE。 */
BOOLEAN KRulesRemove(_In_ RS_U64 serial);

void    KRulesClear(void);
ULONG   KRulesCount(void);

/* 依序匹配（语义见模块头注）；无命中返回 -1，命中返回 action。 */
LONG KRulesMatch(_In_ RS_U32 kind, _In_ PCWSTR process, _In_ PCWSTR target);

/* 把弹框六决策翻成常驻规则（*_ONCE 不落规则返回 FALSE）：
 *   ALLOW_ALL/BLOCK_ALL → process 精确 + target "*" + WILDCARD
 *   ALLOW_TARGET/BLOCK_TARGET → process 精确 + target 精确（flags=0）
 * kind 是待决上下文（文件/联网），调用方带入；out 缓冲由调用方提供；
 * 翻译成功返回 TRUE（调用方再走 KRulesAdd 入表）。 */
BOOLEAN KRuleFromDecision(_In_ RS_U32 decision, _In_ RS_U32 kind,
                          _In_ PCWSTR process, _In_ PCWSTR target,
                          _Out_ RS_U32 *action, _Out_ RS_U32 *flags,
                          _Out_writes_(RS_PROCESS_MAX) PWSTR outProcess,
                          _Out_writes_(RS_TARGET_MAX) PWSTR outTarget);

/* ------------------------------------------------------------------ */
/* KLog — 日志环形缓冲（1024 条 RS_KERNEL_LOG，非分页）+ KSPIN_LOCK      */
/*                                                                      */
/* serial 单调 +1，即拉取游标。批拉取语义（issue #2）：                  */
/*   - 游标落后于最老条目时从最老条目续给——不丢批也不重批；              */
/*   - 一批 ≤ RS_LOG_BATCH_MAX（16）条；                                 */
/*   - 本批为空（环内暂无更多）时 nextCursor=0；给出条目时               */
/*     nextCursor 为本批末条 serial——游标是持久位点，拉到环内            */
/*     最新也不回退，否则游标锁死、后续条目永不可达（见 KLog.c 注）。    */
/* ------------------------------------------------------------------ */

void KLogInit(void);
void KLogUninit(void);

/* 追加一条（time 由实现取 KeQueryInterruptTime；serial 由实现分配）。
 * 进程/目标串超长截断到容量内（日志面宁截不丢）。 */
void KLogAdd(_In_ RS_U32 processId, _In_ RS_U32 kind, _In_ RS_U32 op,
             _In_ RS_U32 action, _In_ PCWSTR process, _In_ PCWSTR target);

/* 拉一批进 batch（出参，容量 RS_LOG_BATCH_MAX 条）；语义见模块头注。 */
void KLogPull(_In_ RS_U64 cursor, _Out_ RS_LOG_BATCH *batch);

/* ------------------------------------------------------------------ */
/* KComm — 与用户态服务的通信口 \RingSealPort                            */
/*                                                                      */
/* ConnectNotify 校验连接方映像名，非 RingSealSvc.exe 拒连接。           */
/* MessageNotifyCallback 分派 RULES_CLEAR/SET/DEL/LOG_PULL/STATS：       */
/* InLen/OutLen 不足一律 STATUS_BUFFER_OVERFLOW，不猜。                  */
/* ------------------------------------------------------------------ */

NTSTATUS KCommInit(_In_ PFLT_FILTER filter);
void    KCommUninit(void);

/* 待决询问：FltSendMessage 等 gAskTimeoutMs；服务不可达/超时/调用方
 * 处于非 PASSIVE_LEVEL（弹框等待只在 PASSIVE 安全）一律回落
 * gDefaultAction 并折成对应 *_ONCE。返回域即弹框六决策
 * RS_DEC_ALLOW_ONCE … RS_DEC_BLOCK_TARGET（ALL/TARGET 回执原样带
 * 给调用方，由调用方经 KRuleFromDecision 落常驻规则，FileOps.c）。
 *
 * 契约对位（取舍成文）：RS_KERNEL_REPLY.decision 的契约语义
 * （RsProto.h）是 RS_ACTION_* 二值；file 面复用该槽直送 RS_DEC_*
 * 六决策，两域 1/2 恰好同值——ALLOW/BLOCK_ONCE 折叠两解相容；
 * 3–6 的 *_ALL/*_TARGET 超出契约二值域。file 面净增、字段未动
 * （契约字段只加不改不删的红线不破）；net 面（后续单）如保持
 * 契约二值折叠，须由服务按 kind 分流折叠。 */
RS_U32 KCommAsk(_Inout_ RS_KERNEL_ASK *ask);

/* ------------------------------------------------------------------ */
/* NetOps — 联网管控（issue #4）：WFP callout 在 ALE_AUTH_CONNECT         */
/*   （v4+v6）按「进程 + 目标 IP:port」判控。规则 allow/block 即决；     */
/*   无规则/ask 异步挂起（ALE 层规范悬置面 FwpsPendOperation0/           */
/*   FwpsCompleteOperation0）等弹框回执，完成后引擎再授权重判。          */
/*   卸载安全：NetStop 排空在途挂起（引用计数 + 事件）后才解注册         */
/*   callout——次序与理由见 NetOps.c NetStop 头注。                       */
/*                                                                      */
/*   NetStart 收 DriverObject——FwpsCalloutRegister1 需要本驱动一只      */
/*   设备对象作注册锚，NetOps.c 内部 IoCreateDevice 自建无名控制         */
/*   设备对象、NetStop 回收（minifilter 体系不另立设备对象，见           */
/*   NetOps.c 头注）。                                                   */
/* ------------------------------------------------------------------ */

NTSTATUS NetStart(_In_ PDRIVER_OBJECT driverObject);
void     NetStop(void);

/* WFP 注册锚设备对象只读取用（issue #27：KTraffic 复用同锚——
 * 取用面只在 NetStart 成功之后调用） */
PDEVICE_OBJECT NetGetDeviceObject(void);

/* ------------------------------------------------------------------ */
/* KTraffic — 流量统计内核引擎（issue #27）：WFP 每应用字节计数 +          */
/*   代理归账。六层 callout（ALE_FLOW_ESTABLISHED_V4/V6 建流上下文 +       */
/*   STREAM_V4/V6 计 TCP + DATAGRAM_DATA_V4/V6 计 UDP）；归账纯函数        */
/*   语义与 common/RsTraffic.c 同构（tests/test_traffic.c 真值表锁）。     */
/*   启动在 NetStart 之后（复用其注册锚设备对象），停止先于 NetStop        */
/*   （逆序排空——callout 解注册契约清 flow 上下文，次序成文见              */
/*   KTraffic.c 头注）。                                                 */
/* ------------------------------------------------------------------ */

NTSTATUS KTrafficStart(_In_ PDEVICE_OBJECT deviceObject);
void     KTrafficStop(void);

/* 消息面（KComm 分派，PASSIVE_LEVEL）：
 *   TRAFFIC_PULL：槽位下标游标批拉（契约 RsProto.h 成文：cursor=0 从头，
 *     nextCursor 非 0=续位下标、0=表尽）；
 *   PROXY_SYNC：代理进程集+端口集整组替换（覆盖式快照换指针）；
 *   TRAFFIC_RESET：计数清零（映像登记保留，槽位无悬挂面）。 */
void     KTrafficPull(_In_ RS_U64 cursor, _Out_ RS_WIRE_TRAFFIC_BATCH *batch);
NTSTATUS KTrafficProxySync(_In_ const RS_WIRE_PROXY_SYNC *syncMsg);
void     KTrafficReset(void);

/* ------------------------------------------------------------------ */
/* FileOps — 文件拦截面（issue #3）：三个 IRP_MJ pre-callback            */
/*   CREATE：DesiredAccess 映射 READ/WRITE（同有按写报）；WRITE：已开    */
/*   文件复查写意图，分页 IO 硬旁路；SET_INFORMATION：改名/删除/基础     */
/*   属性 → MODIFY，其余放行。三回调共用决策路径（FileOps.c 头注）。     */
/* ------------------------------------------------------------------ */

FLT_PREOP_CALLBACK_STATUS
RsPreCreate(_Inout_ PFLT_CALLBACK_DATA Data,
            _In_ PCFLT_RELATED_OBJECTS FltObjects,
            _Flt_CompletionContext_Outptr_ PVOID *CompletionContext);

FLT_PREOP_CALLBACK_STATUS
RsPreWrite(_Inout_ PFLT_CALLBACK_DATA Data,
           _In_ PCFLT_RELATED_OBJECTS FltObjects,
           _Flt_CompletionContext_Outptr_ PVOID *CompletionContext);

FLT_PREOP_CALLBACK_STATUS
RsPreSetInfo(_Inout_ PFLT_CALLBACK_DATA Data,
             _In_ PCFLT_RELATED_OBJECTS FltObjects,
             _Flt_CompletionContext_Outptr_ PVOID *CompletionContext);

#endif /* RS_RINGSEAL_H */
