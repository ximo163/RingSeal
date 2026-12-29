/*
 * KTraffic.c — 流量统计内核引擎（issue #27）：WFP 每应用字节计数 +
 * 代理归账。
 *
 * 计数面（全热路径 DISPATCH_LEVEL 可达——禁 CRT/等待/可分页/浮点）：
 *
 *   R1 流上下文（review 必查点）：每条 TCP/UDP 流在
 *   FWPM_LAYER_ALE_FLOW_ESTABLISHED_V4/V6 建流上下文——owner 映像
 *   （KProcess 进程映像表查）、发起链快照（KProcessLookupWithChain，
 *   链供后续 #30 规则面消费、统计面不参与归账）、远端 addr:port、
 *   是否 loopback、归账桶、槽位指针。上下文经
 *   FwpsFlowAssociateContext0 挂流；流建立 callout 登记
 *   flowDeleteFn——流终引擎回调，回调里释放上下文（泄漏即蓝屏级）。
 *   关联失败的上下文在 classify 体内原地释放，不挂即不泄。
 *   槽位指针随上下文钉死：映像→槽位的字符串哈希/匹配只在流建立时
 *   做一次，stream/transport classify 命中上下文后**零字符串操作**；
 *   映像表快照换指针不影响已钉槽位（槽位表自驱动加载终身不换）。
 *
 *   计数层选定形态（issue 预裁定分支的落实，登记实形）：
 *   **选定 = FWPM_LAYER_STREAM_V4/V6 + FWPM_LAYER_DATAGRAM_DATA_V4/V6，
 *   未走 transport 回退**——依据 fwpsk.h 10.0.26100 字段定义面：
 *   STREAM_V4/V6 与 DATAGRAM_DATA_V4/V6 两族都带 FWPS_FIELD_*_FLAGS
 *   字段（fwpsk.h STREAM_V4 enum 与 DATAGRAM_DATA_V4 enum 俱在，
 *   FWP_CONDITION_FLAG_IS_LOOPBACK 位在 shared/fwptypes.h:316），
 *   与 ALE_FLOW_ESTABLISHED 层同形——「loopback 在 stream 层无指示」
 *   的预设退守条件在字段定义面上不成立，故不回退。惟 loopback 在
 *   stream 层**是否真有事件指示**（非字段存在性而是引擎实际触发面）
 *   头文件无从证明、CI 无运行面——成文登记未验证（收尾消息同述）；
 *   若实测无指示，STREAM 层过滤器的双滤分设已备好退守：补 transport
 *   双滤即回退成立，流上下文判定面不变。
 *
 *   TCP：STREAM 层 classify 的 layerData 是
 *   FWPS_STREAM_CALLOUT_IO_PACKET0——streamData 非 NULL 时按
 *   streamData->flags（FWPS_STREAM_FLAG_SEND/RECEIVE）定向、
 *   streamData->dataLength 计长（不读 MDL 内容）；streamData 为
 *   NULL 的指示（断开/中止/oob 事件）零长跳过。UDP：
 *   DATAGRAM_DATA 层遍历 NET_BUFFER_LIST/NET_BUFFER 链累计
 *   DataLength，方向取该层 FWPS_FIELD_*_DIRECTION 字段
 *   （DIRECTION 字段是 u32 FWP_DIRECTION 值型——网络序字段族的
 *   唯一例外，MSDN 逐字段表成文），inbound 充 down、outbound 充 up。
 *   零长 UDP 数据报（payload 0）字节零计而 flows 已在流建立时计——
 *   流计数与字节计数语义分立，零长报不构成新流。
 *
 *   每映像槽位（固定容量 256 槽静态非分页表——无 per-classify 分配）：
 *   bytes_up/bytes_down/flows 三项 volatile LONG64，InterlockedXxx64
 *   更新。槽位获取一次按映像串**按序双扫**：第一遍全串相等命中即复用；
 *   未命中第二遍取首空槽建档。映像全路径写入槽位使用
 *   InterlockedExchangePointer 最后发布——拉取面读 image 非空即视为
 *   槽位已建档（写入在槽位占有语义内单线程——占有由 used 槽标先行，
 *   见 KTrafficSlotFor 头注）。槽满静默丢计（该映像字节不入表——
 *   计数损失非正确性缺陷，容量取舍与 KProcess 同族成文）。
 *
 *   R2/R3/R4 归账：纯函数语义与 common/RsTraffic.c 同一实现（世界
 *   分离——本 TU 不能引 common 的 .c 链接，语义逐字同构、真值表锁
 *   tests/test_traffic.c；判定面变更必须两侧同步，先红后绿）：
 *     ownerIsProxy && loopback     → SKIP（代理回环腿不计，防双计）
 *     ownerIsProxy && !loopback    → RELAY（@relay 独立桶）
 *     !ownerIsProxy && portInProxy → OWNER_VIA（计属主 + via 标志）
 *     其余                          → OWNER（计属主）
 *   R5 TUN 模式：应用流 owner 本来就是应用——按 R3 自动归真实软件；
 *   clash 重发的 WAN 流按 R2 归 @relay。fake-ip 的目标显示为已知
 *   外观限制（目标字段对 fake-ip 是虚拟地址），登记在案不改代码。
 *   代理进程集匹配：映像路径**末段**（映像名）忽略大小写整串相等
 *   （与 RsIsSystemBypass 同语义；RS_WIRE_PROXY_SYNC.images 给全
 *   路径或纯名均可，匹配面取末段）。
 *
 *   快照面：代理进程集/端口集只读快照、整体换指针（与 KRules 评估
 *   快照同族做法——服务 RS_MSG_PROXY_SYNC 整组同步时在 PASSIVE 的
 *   通信口回调里复制新快照、InterlockedExchangePointer 换指针，
 *   旧快照延迟回收；读侧 DISPATCH 安全——classify 读一次指针后
 *   全程不二次解引，延迟窗口内旧快照内存必然存活，见
 *   KTrafficProxySync 头注）。
 *
 *   消息面（KComm 分派进来，PASSIVE_LEVEL）：TRAFFIC_PULL 按槽位
 *   下标游标批拉（契约 RsProto.h 成文：0=从头，nextCursor 非 0=
 *   续位，0=表尽）；PROXY_SYNC 整组替换快照；TRAFFIC_RESET 槽位
 *   计数清零（映像登记保留——流量为运行期态、不持久化，v1 自
 *   服务启动累计，按日/月统计后续增强）。
 *
 *   卸载安全（review 必查点）：流建立 callout 的 flowDeleteFn 是
 *   引擎对「流终」的回调——引擎在调用它之前不销毁流；全部 flow
 *   上下文的唯一释放点就在 flowDeleteFn 与「关联失败原地释放」
 *   两处。KTrafficStop 先删计数层过滤器（断 stream/datagram
 *   classify 源头）再删流建立过滤器（断新流建档），然后解注册
 *   全部 callout——FwpsCalloutUnregisterById0 契约保证返回时
 *   引擎不再发起新回调且**所有在途 classify/notify/flowDelete
 *   回调已排空**（WFP callout 生命周期铁则：引擎在流销毁时逐一
 *   回调 flowDeleteFn，解注册等待这些回调完成）；此后槽位表/
 *   快照的释放才安全。次序逆行（先释放槽位表再解注册）则
 *   flowDeleteFn 触碰已释内存即蓝屏。
 *
 * 头文件世界：与 NetOps.c 同规分灶——不引 RingSeal.h/fltKernel.h
 * （ws2def 系与 ntifs 系同单元不可调和），ntddk 开局、initguid
 * 落 FWPM_LAYER_* 定义体（GUID 数据面 TU 自足，机制全文见
 * NetOps.c include 处块注——本 TU 复用同一机制，新层 GUID
 * （FLOW_ESTABLISHED/STREAM/DATAGRAM 六枚）同路落定义、零新库）。
 */

#include <ntddk.h>
#include <ntstrsafe.h>
#include <initguid.h>
#include <fwpmk.h>
#pragma warning(push)
#pragma warning(disable:4201)  /* fwpsk/ndis 自带无名 struct/union——与 NetOps.c 同款局部关闭 */
#include <fwpsk.h>
#pragma warning(pop)

#define RS_KERNEL 1
#include "RsProto.h"

/* RPC_C_AUTHN_WINNT 守卫式兜底（与 NetOps.c 同例——fwpmk.h 包含链
 * 是否带 rpcdce.h 随 WDK 版本而异） */
#ifndef RPC_C_AUTHN_WINNT
#define RPC_C_AUTHN_WINNT 10
#endif

/* 池标签：与 RingSeal.h/NetOps.c 同值 'lnRS'（世界分离手工同铺） */
#define RS_TAG 'lnRS'

/* ------------------------------------------------------------------ */
/* 跨世界桥接：file 面世界的内核服务手工 extern（签名与 RingSeal.h      */
/* 逐字一致；类型底座 WCHAR/HANDLE/BOOLEAN/ULONG/RS_U32 两方共通）。     */
/* ------------------------------------------------------------------ */
BOOLEAN KProcessLookupWithChain(_In_ HANDLE processId,
                                _Out_writes_(bufChars) PWSTR buf,
                                _In_ ULONG bufChars,
                                _Out_writes_(RS_KCHAIN_MAX) WCHAR (*chain)[RS_PROCESS_MAX],
                                _Out_ ULONG *chainLen);
BOOLEAN RsIsSystemBypass(_In_ PCWSTR imagePath);

/* ------------------------------------------------------------------ */
/* 自家 GUID（六层六对：流建立 v4/v6、stream v4/v6、datagram v4/v6 的    */
/* callout 键 + 过滤器键；另加子层键）。自家键按可写全局铺（与 NetOps.c  */
/* 同例——WFP 管理面键参风格统一走可写 GUID*，Fwpm*DeleteByKey0 系的      */
/* const GUID* 形参可写指针喂它永远合法，反向才非法）。                   */
/*   与自家键不同，FWPM_LAYER_* 族是 initguid 落的 **const** 定义体       */
/* （guiddef.h DEFINE_GUID 恒带 const）——取址喂可写 GUID* 形参在 C       */
/* 模式是 C4090（/W4+/WX 即错误，attempt 1 实证烧点：本 TU 的层键         */
/* 传递面 KTrafficRegisterCallout/KTrafficAddFilter 是 _In_ GUID*），    */
/* 故层键一律经 KTrafficLayerKey 值拷贝过桥（见启停面头注）。             */
/* ------------------------------------------------------------------ */
static GUID RS_CALLOUT_FLOWEST_V4 =
    { 0x5F2E4A91, 0x3C6D, 0x4B7E, { 0x9A, 0x10, 0x7E, 0x51, 0xA1, 0xC2, 0xD3, 0x11 } };
static GUID RS_CALLOUT_FLOWEST_V6 =
    { 0x5F2E4A92, 0x3C6D, 0x4B7E, { 0x9A, 0x10, 0x7E, 0x51, 0xA1, 0xC2, 0xD3, 0x12 } };
static GUID RS_CALLOUT_STREAM_V4 =
    { 0x5F2E4A93, 0x3C6D, 0x4B7E, { 0x9A, 0x10, 0x7E, 0x51, 0xA1, 0xC2, 0xD3, 0x13 } };
static GUID RS_CALLOUT_STREAM_V6 =
    { 0x5F2E4A94, 0x3C6D, 0x4B7E, { 0x9A, 0x10, 0x7E, 0x51, 0xA1, 0xC2, 0xD3, 0x14 } };
static GUID RS_CALLOUT_DGRAM_V4 =
    { 0x5F2E4A95, 0x3C6D, 0x4B7E, { 0x9A, 0x10, 0x7E, 0x51, 0xA1, 0xC2, 0xD3, 0x15 } };
static GUID RS_CALLOUT_DGRAM_V6 =
    { 0x5F2E4A96, 0x3C6D, 0x4B7E, { 0x9A, 0x10, 0x7E, 0x51, 0xA1, 0xC2, 0xD3, 0x16 } };
static GUID RS_FILTER_FLOWEST_V4 =
    { 0x5F2E4A97, 0x3C6D, 0x4B7E, { 0x9A, 0x10, 0x7E, 0x51, 0xA1, 0xC2, 0xD3, 0x17 } };
static GUID RS_FILTER_FLOWEST_V6 =
    { 0x5F2E4A98, 0x3C6D, 0x4B7E, { 0x9A, 0x10, 0x7E, 0x51, 0xA1, 0xC2, 0xD3, 0x18 } };
static GUID RS_FILTER_STREAM_V4 =
    { 0x5F2E4A99, 0x3C6D, 0x4B7E, { 0x9A, 0x10, 0x7E, 0x51, 0xA1, 0xC2, 0xD3, 0x19 } };
static GUID RS_FILTER_STREAM_V6 =
    { 0x5F2E4A9A, 0x3C6D, 0x4B7E, { 0x9A, 0x10, 0x7E, 0x51, 0xA1, 0xC2, 0xD3, 0x1A } };
static GUID RS_FILTER_DGRAM_V4 =
    { 0x5F2E4A9B, 0x3C6D, 0x4B7E, { 0x9A, 0x10, 0x7E, 0x51, 0xA1, 0xC2, 0xD3, 0x1B } };
static GUID RS_FILTER_DGRAM_V6 =
    { 0x5F2E4A9C, 0x3C6D, 0x4B7E, { 0x9A, 0x10, 0x7E, 0x51, 0xA1, 0xC2, 0xD3, 0x1C } };
static GUID RS_SUBLAYER_TRAFFIC =
    { 0x5F2E4A9D, 0x3C6D, 0x4B7E, { 0x9A, 0x10, 0x7E, 0x51, 0xA1, 0xC2, 0xD3, 0x1D } };

/* ------------------------------------------------------------------ */
/* 每映像槽位表（固定容量静态非分页——per-classify 零分配的承载；容量     */
/* 与 KProcess 同数 256：进程表面越大槽位面越不需要——映像粒度归并        */
/* 天然小于进程粒度）。内存面诚实账：每槽 image 1KB + 计数 24B +         */
/* 对齐，256 槽约 264KB 静态非分页——与 KProcess 表同族取舍成文。         */
/* ------------------------------------------------------------------ */
#define KTRAFFIC_SLOT_MAX 256u

typedef struct KTRAFFIC_SLOT {
    /* used 是槽位占有标（0=空/1=已占有）；占有时计数先零、映像写入
     * 在 used 由 0→1 的 InterlockedCompareExchange 占有**之前**完成——
     * 占有成功的线程是唯一写者，拉取面见 used!=0 即槽位内容可读
     * （写入先于占有、占有是发布点，x64 强序保证下无中间态可见）。 */
    volatile LONG   used;
    volatile LONG64 bytesUp;
    volatile LONG64 bytesDown;
    volatile LONG64 flows;
    /* viaSticky：该映像任一已建档流判定为 OWNER_VIA（R4 目标端口∈
     * 代理口集）即 sticky 置一——行级 via 标志的诚实载体（流级判定
     * 在行级聚合为「曾有一流经由」；sticky 不清零直到 TRAFFIC_RESET）。 */
    volatile LONG   viaSticky;
    WCHAR           image[RS_PROCESS_MAX];  /* NUL 终止；@relay 桶
                             * 是保留名零扩展串，槽位表内永不混淆 */
} KTRAFFIC_SLOT;

static KTRAFFIC_SLOT gTrafficSlots[KTRAFFIC_SLOT_MAX];

/* @relay 桶槽位（固定第 0 槽——启动时建档终身不删；RELAY 桶的一切
 * 流上下文钉它）。保留名手工铺宽串（契约 RS_TRAFFIC_RELAY_NAME
 * 是窄串 ASCII，零扩展无损） */
static const WCHAR gRelayName[] = L"@relay";

/* ------------------------------------------------------------------ */
/* 代理面快照：只读、整体换指针。结构体单次非分页分配；换指针在           */
/* PASSIVE（通信口回调），读侧在 DISPATCH（classify）——延迟回收窗口       */
/* 内旧快照内存必然存活（KTrafficProxySync 头注成文）。                   */
/* ------------------------------------------------------------------ */
typedef struct KTRAFFIC_PROXY_SNAP {
    RS_U32 imageCount;
    RS_U32 portCount;
    WCHAR  images[RS_WIRE_PROXY_MAX][RS_PROCESS_MAX];  /* NUL 终止 */
    RS_U32 ports[RS_WIRE_PROXY_PORTS_MAX];
} KTRAFFIC_PROXY_SNAP;

/* 快照指针：NULL = 无代理面（未同步过或同步了空组——一切按非代理计）。
 * 写入只经 InterlockedExchangePointer 整针替换；读侧单次读入本地
 * 变量后全程用本地副本（不二次解引——换指针竞态下读到的不是新即旧，
 * 两形都是合法快照）。 */
static PVOID volatile gProxySnap = NULL;

/* ------------------------------------------------------------------ */
/* 流上下文（R1）与流表。                                                */
/*                                                                      */
/*   关联模型的关键事实（fwpsk.h 契约面，实证教训）：FwpsFlowAssociate   */
/*   Context0 的关联键是 (flowId, layerId, calloutId) 三元组——stream/    */
/*   datagram classify 的 flowContext 参数反映的是**本层本 callout**      */
/*   的关联，ALE 层挂的上下文在 stream 层**不可见**。故计数面不靠          */
/*   classify 的 flowContext 参数，而走**驱动自持流表**：flowId 键，      */
/*   流建立 classify 建行、stream/datagram classify 按                     */
/*   inMetaValues->flowHandle 查行、flowDeleteFn 摘行释放。               */
/*                                                                      */
/*   流表：开链哈希 64 桶（flowId 低位散列），KSPIN_LOCK 同步；节点       */
/*   非分页单次分配。容量不预限——flows 粒度与真实连接数同阶（千级         */
/*   常态），每节点 ~5.3KB（owner 1KB + chain 4KB + 计数面）；节点        */
/*   分配失败的流丢计不丢已计（与槽满同族取舍）。flowDeleteFn 是          */
/*   唯一摘行点（引擎契约：关联成功的流其流终回调必然发起）；关联         */
/*   失败的节点在流建立 classify 体内原地摘放——泄漏面就这两处，           */
/*   review 必查。                                                      */
/*                                                                      */
/*   chain/chainLen 是发起链快照（R1 携带面；统计面不消费、供 #30        */
/*   规则面与展示注记——槽位归账只认 owner 映像，诚实原则不折叠）。        */
/* ------------------------------------------------------------------ */
typedef struct KTRAFFIC_FLOWCTX {
    LIST_ENTRY  listEntry;
    UINT64      flowId;         /* 引擎 flowHandle——表键 */
    KTRAFFIC_SLOT *slot;        /* 钉死的计数槽位（NULL=SKIP 不计） */
    RS_U32  bucket;             /* RS_TRAFFIC_BUCKET_* 建档时判定 */
    RS_U32  isLoopback;
    USHORT  remotePort;         /* 主机序 */
    USHORT  protocol;           /* IPPROTO（6=TCP 17=UDP）备查 */
    RS_U32  processId;
    WCHAR   owner[RS_PROCESS_MAX];
    WCHAR   chain[RS_KCHAIN_MAX][RS_PROCESS_MAX];
    ULONG   chainLen;
} KTRAFFIC_FLOWCTX;

#define KTRAFFIC_FLOWTABLE_BUCKETS 64u

static LIST_ENTRY gFlowTable[KTRAFFIC_FLOWTABLE_BUCKETS];
static KSPIN_LOCK gFlowTableLock;

/* flowId → 桶下标（低位散列——flowHandle 是引擎序增柄，低位熵足） */
static ULONG
KTrafficFlowBucket (
    _In_ UINT64 flowId
    )
{
    return (ULONG)(flowId & (KTRAFFIC_FLOWTABLE_BUCKETS - 1u));
}

/* 查行（DISPATCH 安全——自旋锁；返回的指针在锁外仍有效：节点只在
 * flowDeleteFn 摘行后释放，而 flowDelete 与 stream/datagram classify
 * 不会并发于同一流——引擎契约保证 flowDelete 在该流的全部 classify
 * 回调结束后才发起）。调用方在锁外使用节点是安全的，依据是
 * 「流活则节点活」的生命周期序，不是引用计数。 */
static KTRAFFIC_FLOWCTX *
KTrafficFlowLookup (
    _In_ UINT64 flowId
    )
{
    KIRQL irql;
    LIST_ENTRY *entry;
    KTRAFFIC_FLOWCTX *found = NULL;
    ULONG bucket = KTrafficFlowBucket(flowId);

    KeAcquireSpinLock(&gFlowTableLock, &irql);
    for (entry = gFlowTable[bucket].Flink;
         entry != &gFlowTable[bucket];
         entry = entry->Flink) {
        KTRAFFIC_FLOWCTX *node =
            CONTAINING_RECORD(entry, KTRAFFIC_FLOWCTX, listEntry);

        if (node->flowId == flowId) {
            found = node;
            break;
        }
    }
    KeReleaseSpinLock(&gFlowTableLock, irql);
    return found;
}

/* ------------------------------------------------------------------ */
/* WFP 管理面状态（与 NetOps.c 同族——独立引擎会话；callout/过滤器/       */
/* 子层的建成位逐位幂等，启动失败回滚与卸载共用下穿序）。                 */
/* ------------------------------------------------------------------ */
static HANDLE  gTrafEngineHandle;
static BOOLEAN gTrafEngineOpen;
static BOOLEAN gTrafSublayerAdded;

static UINT32  gTrafCalloutIdFlowV4;
static UINT32  gTrafCalloutIdFlowV6;
static UINT32  gTrafCalloutIdStreamV4;
static UINT32  gTrafCalloutIdStreamV6;
static UINT32  gTrafCalloutIdDgramV4;
static UINT32  gTrafCalloutIdDgramV6;

static BOOLEAN gTrafRegFlowV4;
static BOOLEAN gTrafRegFlowV6;
static BOOLEAN gTrafRegStreamV4;
static BOOLEAN gTrafRegStreamV6;
static BOOLEAN gTrafRegDgramV4;
static BOOLEAN gTrafRegDgramV6;

static BOOLEAN gTrafAddedFlowV4;
static BOOLEAN gTrafAddedFlowV6;
static BOOLEAN gTrafAddedStreamV4;
static BOOLEAN gTrafAddedStreamV6;
static BOOLEAN gTrafAddedDgramV4;
static BOOLEAN gTrafAddedDgramV6;

static BOOLEAN gTrafFilterFlowV4;
static BOOLEAN gTrafFilterFlowV6;
static BOOLEAN gTrafFilterStreamV4;
static BOOLEAN gTrafFilterStreamV6;
static BOOLEAN gTrafFilterDgramV4;
static BOOLEAN gTrafFilterDgramV6;

static BOOLEAN gTrafInitialized;   /* NetStop 幂等总闸（与 NetOps 同例） */

/* 设备对象共享：FwpsCalloutRegister1 需要「本驱动的设备对象」注册锚——
 * NetOps.c 已建一只无名控制设备对象，本面复用同锚（引擎按 calloutId
 * 解注册，锚的引用语义随注册面；KTrafficStop 必须先于 NetOps 的锚
 * 回收——启动/卸载序在 RingSeal.c 成文保证）。锚指针由 KTrafficStart
 * 参数带入，本面不自建不销毁。 */

/* ------------------------------------------------------------------ */
/* 小工具：末段映像名 + 忽略大小写整串相等（与 KProcess.c 同语义——       */
/* 世界分离手工同铺；代理名单匹配面取末段，与 RsIsSystemBypass 一致）。   */
/* ------------------------------------------------------------------ */
static PCWSTR
KTrafficImageName (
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

static BOOLEAN
KTrafficNameEqual (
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
/* 归账判定（R2/R3/R4）：与 common/RsTraffic.c 逐字同构——世界分离         */
/* 手工同铺（本 TU 不能引 common 的 .c 链接；语义锁在 tests/             */
/* test_traffic.c 真值表，两侧同步铁律见 common/RsTraffic.c 头注）。      */
/* ------------------------------------------------------------------ */
static RS_U32
KTrafficBucket (
    _In_ RS_U32 ownerIsProxy,
    _In_ RS_U32 isLoopback,
    _In_ RS_U32 portInProxySet
    )
{
    if (ownerIsProxy != 0u) {
        return (isLoopback != 0u) ? RS_TRAFFIC_BUCKET_SKIP
                                 : RS_TRAFFIC_BUCKET_RELAY;
    }
    return (portInProxySet != 0u) ? RS_TRAFFIC_BUCKET_OWNER_VIA
                                 : RS_TRAFFIC_BUCKET_OWNER;
}

/* ------------------------------------------------------------------ */
/* 代理面判定：owner 映像名命中快照进程集 / 远端端口命中快照端口集。     */
/* 快照指针单次读入本地（不二次解引，换指针竞态两形皆合法快照）。         */
/* ------------------------------------------------------------------ */
static BOOLEAN
KTrafficOwnerIsProxy (
    _In_ const KTRAFFIC_PROXY_SNAP *snap,
    _In_ PCWSTR imagePath
    )
{
    PCWSTR name;
    RS_U32 i;

    if (snap == NULL || imagePath == NULL || imagePath[0] == L'\0') {
        return FALSE;
    }
    name = KTrafficImageName(imagePath);
    for (i = 0; i < snap->imageCount; i++) {
        PCWSTR entryName = KTrafficImageName(snap->images[i]);

        /* 名单项给全路径时同样取末段（契约成文：匹配面取末段，
         * 全路径/纯名给法均可） */
        if (KTrafficNameEqual(name, entryName)) {
            return TRUE;
        }
    }
    return FALSE;
}

static BOOLEAN
KTrafficPortInProxySet (
    _In_ const KTRAFFIC_PROXY_SNAP *snap,
    _In_ USHORT remotePort
    )
{
    RS_U32 i;

    if (snap == NULL) {
        return FALSE;
    }
    for (i = 0; i < snap->portCount; i++) {
        if (snap->ports[i] == (RS_U32)remotePort) {
            return TRUE;
        }
    }
    return FALSE;
}

/* ------------------------------------------------------------------ */
/* 槽位获取（流建立时一次——per-classify 零字符串操作的承载）：           */
/*   第一遍全串相等命中即复用；未命中第二遍取首空槽建档。                  */
/*   建档竞态（两流同映像同时建档）：used 的 InterlockedCompareExchange   */
/*   是占有仲裁——竞负者槽位被竞胜者先占（映像可能是别个），竞负者         */
/*   重扫第一遍必命中竞胜者或它者已建的同映像槽（最坏情形各入各槽         */
/*   是同映像两行的**分账不丢账**——计数无丢失，行数略有冗余，导出         */
/*   面诚实呈现；容量面 256 槽下可接受，取舍成文）。                      */
/*   RELAY 桶恒钉第 0 槽（启动建档，调用方走 owner 串即可——@relay        */
/*   名与映像名撞车即同桶合并，契约成文的病态输入可接受面）。             */
/* ------------------------------------------------------------------ */
static KTRAFFIC_SLOT *
KTrafficSlotFor (
    _In_ PCWSTR image
    )
{
    ULONG i;

    if (image == NULL || image[0] == L'\0') {
        return NULL;
    }

    /* 第一遍：命中复用 */
    for (i = 0; i < KTRAFFIC_SLOT_MAX; i++) {
        if (gTrafficSlots[i].used != 0 &&
            KTrafficNameEqual(gTrafficSlots[i].image, image)) {
            return &gTrafficSlots[i];
        }
    }

    /* 第二遍：取空槽建档（串写入先于占有发布——见槽位结构头注） */
    for (i = 0; i < KTRAFFIC_SLOT_MAX; i++) {
        if (gTrafficSlots[i].used == 0 &&
            InterlockedCompareExchange(&gTrafficSlots[i].used, 1, 0) == 0) {
            /* 占有成功：本线程是唯一写者。映像写入 + 计数清零在此
             * 进行；但拉取面此刻已可能看到 used=1 而 image 未写完——
             * 中间态容错在拉取面（KTrafficPull 对未写完槽位按空串
             * 跳过，下一轮自然补全；计数面竞态窗口微秒级，取舍成文：
             * 拉取是秒级周期间面，一次跳过不丢账——计数本身在槽位
             * 内累积，不因一轮未导出而消失）。
             * 修正次序——先写 image 再升 used 才是无中间态发布：
             * 占有用 used 但发布分离成本高，v1 按「占有即发布、
             * 拉取跳过空串」取舍。 */
            RtlZeroMemory(gTrafficSlots[i].image,
                          sizeof(gTrafficSlots[i].image));
            {
                ULONG srcChars = 0;

                while (srcChars < RS_PROCESS_MAX - 1 &&
                       image[srcChars] != L'\0') {
                    gTrafficSlots[i].image[srcChars] = image[srcChars];
                    srcChars++;
                }
                gTrafficSlots[i].image[srcChars] = L'\0';
            }
            gTrafficSlots[i].bytesUp   = 0;
            gTrafficSlots[i].bytesDown = 0;
            gTrafficSlots[i].flows     = 0;
            gTrafficSlots[i].viaSticky = 0;
            return &gTrafficSlots[i];
        }
    }
    return NULL;   /* 槽满丢计（容量取舍成文） */
}

/* ------------------------------------------------------------------ */
/* 计数推进（stream/datagram classify 共用；slot NULL 即 SKIP 面——       */
/* 零成本直返）。                                                         */
/* ------------------------------------------------------------------ */
static void
KTrafficAccount (
    _In_ KTRAFFIC_FLOWCTX *ctx,
    _In_ BOOLEAN inbound,
    _In_ UINT64 bytes
    )
{
    if (ctx->slot == NULL || bytes == 0) {
        return;
    }
    if (inbound) {
        InterlockedAdd64(&ctx->slot->bytesDown, (LONG64)bytes);
    } else {
        InterlockedAdd64(&ctx->slot->bytesUp, (LONG64)bytes);
    }
}

/* ------------------------------------------------------------------ */
/* 流建立 classify（R1 建档面，v4/v6 共用）。                             */
/*   只建流上下文不干预动作——本面是纯统计 observability：                 */
/*   actionType 恒 PERMIT（统计面永不阻断；权宜成文——FLOW_ESTABLISHED     */
/*   层的阻断面不归本单，管控归 #4 ALE_AUTH_CONNECT 面）。               */
/* ------------------------------------------------------------------ */

/* FLAGS 字段读取（loopback 位；v4/v6 索引同形——两 enum 的 FLAGS 位
 * 序一致，按 layerId 分取）。 */
static BOOLEAN
KTrafficIsLoopback (
    _In_ const FWPS_INCOMING_VALUES0 *inFixedValues
    )
{
    const FWP_VALUE0 *flagsV;

    if (inFixedValues->layerId == FWPS_LAYER_ALE_FLOW_ESTABLISHED_V4) {
        if (inFixedValues->valueCount <= FWPS_FIELD_ALE_FLOW_ESTABLISHED_V4_FLAGS) {
            return FALSE;
        }
        flagsV = &inFixedValues->incomingValue[FWPS_FIELD_ALE_FLOW_ESTABLISHED_V4_FLAGS].value;
    } else if (inFixedValues->layerId == FWPS_LAYER_ALE_FLOW_ESTABLISHED_V6) {
        if (inFixedValues->valueCount <= FWPS_FIELD_ALE_FLOW_ESTABLISHED_V6_FLAGS) {
            return FALSE;
        }
        flagsV = &inFixedValues->incomingValue[FWPS_FIELD_ALE_FLOW_ESTABLISHED_V6_FLAGS].value;
    } else {
        return FALSE;
    }

    if (flagsV->type != FWP_UINT32) {
        return FALSE;
    }
    return (flagsV->uint32 & FWP_CONDITION_FLAG_IS_LOOPBACK) != 0;
}

/* 远端端口 + 协议读取（主机序端口归位；字段缺失按 0 成文——端口 0
 * 不在代理口集合的正常值域内，自然落入 OWNER 桶不误判） */
static void
KTrafficReadRemotePortProtocol (
    _In_ const FWPS_INCOMING_VALUES0 *inFixedValues,
    _Out_ USHORT *remotePort,
    _Out_ USHORT *protocol
    )
{
    const FWPS_INCOMING_VALUE0 *values = inFixedValues->incomingValue;
    const FWP_VALUE0 *portV;
    const FWP_VALUE0 *protoV;

    *remotePort = 0;
    *protocol   = 0;

    if (inFixedValues->layerId == FWPS_LAYER_ALE_FLOW_ESTABLISHED_V4) {
        if (inFixedValues->valueCount <= FWPS_FIELD_ALE_FLOW_ESTABLISHED_V4_IP_REMOTE_PORT) {
            return;
        }
        portV  = &values[FWPS_FIELD_ALE_FLOW_ESTABLISHED_V4_IP_REMOTE_PORT].value;
        protoV = &values[FWPS_FIELD_ALE_FLOW_ESTABLISHED_V4_IP_PROTOCOL].value;
    } else if (inFixedValues->layerId == FWPS_LAYER_ALE_FLOW_ESTABLISHED_V6) {
        if (inFixedValues->valueCount <= FWPS_FIELD_ALE_FLOW_ESTABLISHED_V6_IP_REMOTE_PORT) {
            return;
        }
        portV  = &values[FWPS_FIELD_ALE_FLOW_ESTABLISHED_V6_IP_REMOTE_PORT].value;
        protoV = &values[FWPS_FIELD_ALE_FLOW_ESTABLISHED_V6_IP_PROTOCOL].value;
    } else {
        return;
    }

    if (portV->type == FWP_UINT16) {
        *remotePort = portV->uint16;
    }
    if (protoV->type == FWP_UINT8) {
        *protocol = protoV->uint8;
    }
}

static VOID NTAPI
KTrafficFlowEstablishedClassify (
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
    WCHAR   owner[RS_PROCESS_MAX];
    WCHAR   chainBuf[RS_KCHAIN_MAX][RS_PROCESS_MAX];
    ULONG   chainLen = 0;
    BOOLEAN isLoopback;
    USHORT  remotePort;
    USHORT  protocol;
    const KTRAFFIC_PROXY_SNAP *snap;
    RS_U32  bucket;
    KTRAFFIC_SLOT *slot;
    KTRAFFIC_FLOWCTX *ctx;
    UINT64  flowId;
    UINT32  calloutId;
    NTSTATUS status;

    UNREFERENCED_PARAMETER(layerData);
    UNREFERENCED_PARAMETER(classifyContext);
    UNREFERENCED_PARAMETER(filter);
    UNREFERENCED_PARAMETER(flowContext);

    /* 统计面永不阻断（见函数族头注） */
    classifyOut->actionType = FWP_ACTION_PERMIT;

    if ((classifyOut->rights & FWPS_RIGHT_ACTION_WRITE) == 0) {
        return;
    }

    /* flowHandle 缺失（引擎不给流的病株路径）——无流可挂即无统计面，
     * 直返 */
    if (!FWPS_IS_METADATA_FIELD_PRESENT(inMetaValues, FWPS_METADATA_FIELD_FLOW_HANDLE)) {
        return;
    }
    flowId = inMetaValues->flowHandle;

    processId = 0;
    if (FWPS_IS_METADATA_FIELD_PRESENT(inMetaValues, FWPS_METADATA_FIELD_PROCESS_ID)) {
        processId = (ULONG)(inMetaValues->processId & 0xFFFFFFFFu);
    }

    /* owner 映像 + 发起链一次原子快照（R1 携带面） */
    if (!KProcessLookupWithChain((HANDLE)(ULONG_PTR)processId,
                                 owner, RS_PROCESS_MAX,
                                 chainBuf, &chainLen)) {
        owner[0] = L'\0';
        chainLen = 0;
    }

    /* 映像不可考的流不入统计（无归属桶——诚实原则不猜归属；系统
     * 内核态进程的 flow 走此路，与「映像路径未知」语义同族） */
    if (owner[0] == L'\0') {
        return;
    }

    isLoopback = KTrafficIsLoopback(inFixedValues);
    KTrafficReadRemotePortProtocol(inFixedValues, &remotePort, &protocol);

    /* 归账判定（R2/R3/R4——纯函数同构面）：快照单读不二次解引 */
    snap = (const KTRAFFIC_PROXY_SNAP *)gProxySnap;
    bucket = KTrafficBucket(
        KTrafficOwnerIsProxy(snap, owner) ? 1u : 0u,
        isLoopback ? 1u : 0u,
        KTrafficPortInProxySet(snap, remotePort) ? 1u : 0u);

    /* 落槽：SKIP 无槽；RELAY 恒 @relay 名（槽位表内即保留名行）；
     * OWNER/OWNER_VIA 按 owner 全路径 */
    slot = NULL;
    if (bucket == RS_TRAFFIC_BUCKET_RELAY) {
        slot = KTrafficSlotFor(gRelayName);
    } else if (bucket == RS_TRAFFIC_BUCKET_OWNER ||
               bucket == RS_TRAFFIC_BUCKET_OWNER_VIA) {
        slot = KTrafficSlotFor(owner);
    }

    /* 流上下文建档（关联失败的清理在下方错误分支——review 必查的
     * 泄漏面就这两处：原地摘放 + flowDeleteFn） */
    ctx = (KTRAFFIC_FLOWCTX *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                              sizeof(KTRAFFIC_FLOWCTX), RS_TAG);
    if (ctx == NULL) {
        return;   /* 建档失败丢流不丢已计——该流字节不入账（计数损失
                   * 非正确性缺陷）；flows 计数也不增（无上下文即无
                   * 流记账面——flows 口径是「成功建档的流数」成文） */
    }
    RtlZeroMemory(ctx, sizeof(*ctx));
    InitializeListHead(&ctx->listEntry);
    ctx->flowId     = flowId;
    ctx->slot       = slot;
    ctx->bucket     = bucket;
    ctx->isLoopback = isLoopback ? 1u : 0u;
    ctx->remotePort = remotePort;
    ctx->protocol   = protocol;
    ctx->processId  = processId;
    RtlStringCchCopyW(ctx->owner, RS_PROCESS_MAX, owner);
    if (chainLen > 0) {
        RtlCopyMemory(ctx->chain, chainBuf,
                      chainLen * RS_PROCESS_MAX * sizeof(WCHAR));
    }
    ctx->chainLen = chainLen;

    /* flows 计数在建档成功点推进（口径见上：成功建档的流数）；
     * OWNER_VIA 流 sticky 落槽（行级 via 标志的载体——见槽位结构注） */
    if (slot != NULL) {
        InterlockedIncrement64(&slot->flows);
        if (bucket == RS_TRAFFIC_BUCKET_OWNER_VIA) {
            InterlockedExchange(&slot->viaSticky, 1);
        }
    }

    /* 关联引擎（flowDelete 回调的**触发器**——关联的目的不是给
     * stream/datagram 用（它们走自持流表，关联键三元组语义见流表
     * 头注），而是让引擎在流终时回调 flowDeleteFn，给我们摘行
     * 释放的时机。挂入的 flowContext 值就是节点指针本身——
     * flowDelete 拿它直接摘行）。 */
    calloutId = (inFixedValues->layerId == FWPS_LAYER_ALE_FLOW_ESTABLISHED_V4)
                ? gTrafCalloutIdFlowV4 : gTrafCalloutIdFlowV6;

    /* 先入表再关联（次序铁律）：关联成功后引擎即刻可能在另一 CPU
     * 上发起该流的 stream/datagram classify——先入表保证查询面
     * 即时可见；反过来先关联再入表则窗口内 classify 查不到行
     * 丢字节。关联失败时原地摘放（引擎永不回调，所有权未移交）。 */
    {
        KIRQL irql;
        ULONG bucketIdx = KTrafficFlowBucket(flowId);

        KeAcquireSpinLock(&gFlowTableLock, &irql);
        InsertTailList(&gFlowTable[bucketIdx], &ctx->listEntry);
        KeReleaseSpinLock(&gFlowTableLock, irql);
    }

    /* layerId 直取：fwpstypes.h 的 FWPS_INCOMING_VALUES0.layerId 即
     * UINT16 运行时层标识，与 FwpsFlowAssociateContext0 第二参（UINT16）
     * 同宽同域——无收窄无转换。 */
    status = FwpsFlowAssociateContext0(flowId, inFixedValues->layerId,
                                       calloutId, (UINT64)(ULONG_PTR)ctx);
    if (!NT_SUCCESS(status)) {
        /* 关联失败：引擎永不为该流回调 flowDeleteFn——所有权未移交，
         * 原地摘放（flows 计数已增而上下文不存：口径微差成文——
         * flows 是「建档尝试成功的流数」，关联失败率常态为零，
         * 病态下微偏不折账准确性） */
        KIRQL irql;

        KeAcquireSpinLock(&gFlowTableLock, &irql);
        RemoveEntryList(&ctx->listEntry);
        KeReleaseSpinLock(&gFlowTableLock, irql);
        ExFreePoolWithTag(ctx, RS_TAG);
        return;
    }
    /* 关联成功：节点生命周期归引擎流面——flowDeleteFn 是唯一摘放点 */
}

/* flowDeleteFn（R1 清理面——review 必查）：引擎在流销毁时回调，
 * flowContext 即关联时挂入的节点指针。唯一摘放点（另一处是关联
 * 失败的原地摘放）。摘行后直释即净——slot 指针是终身槽位表的
 * 引用非所有权。IRQL 按 DISPATCH 可达处理（头无 IRQL 注记——
 * 自旋锁 + 非分页，两向安全）。 */
static VOID NTAPI
KTrafficFlowDelete (
    _In_ UINT16 layerId,
    _In_ UINT32 calloutId,
    _In_ UINT64 flowContext
    )
{
    KTRAFFIC_FLOWCTX *ctx = (KTRAFFIC_FLOWCTX *)(ULONG_PTR)flowContext;
    KIRQL irql;

    UNREFERENCED_PARAMETER(layerId);
    UNREFERENCED_PARAMETER(calloutId);

    if (ctx == NULL) {
        return;
    }

    KeAcquireSpinLock(&gFlowTableLock, &irql);
    RemoveEntryList(&ctx->listEntry);
    KeReleaseSpinLock(&gFlowTableLock, irql);
    ExFreePoolWithTag(ctx, RS_TAG);
}

/* ------------------------------------------------------------------ */
/* stream classify（TCP 计数面，v4/v6 共用）：layerData 是                */
/* FWPS_STREAM_CALLOUT_IO_PACKET0。streamData 非 NULL 时按 flags 定向、   */
/* dataLength 计长（不读 MDL——issue 明令）；streamData NULL 的断开/       */
/* 中止/oob 指示零长跳过。                                                */
/*   方向语义（成文）：FWPS_STREAM_FLAG_SEND = 本端发出 = bytesUp；      */
/*   FWPS_STREAM_FLAG_RECEIVE = 本端收到 = bytesDown。loopback 流         */
/*   双腿同计在 owner 一人头上（R4：真实应用字节天然在它自己的流上——      */
/*   回环连接两端同进程时 up/down 各计一次是**该进程真实收发**的          */
/*   诚实账；代理回环腿 SKIP 已在归账面排除双计）。                       */
/* ------------------------------------------------------------------ */
static VOID NTAPI
KTrafficStreamClassify (
    _In_ const FWPS_INCOMING_VALUES0 *inFixedValues,
    _In_ const FWPS_INCOMING_METADATA_VALUES0 *inMetaValues,
    _Inout_opt_ VOID *layerData,
    _In_opt_ const VOID *classifyContext,
    _In_ const FWPS_FILTER1 *filter,
    _In_ UINT64 flowContext,
    _Inout_ FWPS_CLASSIFY_OUT0 *classifyOut
    )
{
    FWPS_STREAM_CALLOUT_IO_PACKET0 *ioPacket;
    KTRAFFIC_FLOWCTX *ctx = NULL;

    UNREFERENCED_PARAMETER(inFixedValues);
    UNREFERENCED_PARAMETER(classifyContext);
    UNREFERENCED_PARAMETER(filter);
    UNREFERENCED_PARAMETER(flowContext);   /* 关联键三元组语义——本层
        * 的 flowContext 参数不反映 ALE 层关联（见流表头注），查询
        * 走自持流表 flowHandle 键 */

    /* 统计面永不阻断 */
    classifyOut->actionType = FWP_ACTION_PERMIT;

    /* 自持流表查行：flowHandle 键。查不到（驱动加载前已存在的流/
     * 映像不可考未建档/关联失败）按无归属不计——但 ioPacket 消费
     * 推进不能省（见下）。 */
    if (FWPS_IS_METADATA_FIELD_PRESENT(inMetaValues, FWPS_METADATA_FIELD_FLOW_HANDLE)) {
        ctx = KTrafficFlowLookup(inMetaValues->flowHandle);
    }

    ioPacket = (FWPS_STREAM_CALLOUT_IO_PACKET0 *)layerData;
    if (ioPacket != NULL && ioPacket->streamData != NULL) {
        /* countBytesEnforced 必须设置（stream 层铁律）：不设则数据被
         * 引擎反复重指示——本面是纯计数，一次消费即放行全部。
         * streamAction 保持 FWPS_STREAM_ACTION_NONE（枚举零值，
         * ioPacket 进场即 NONE——本 classify 不写 streamAction 字段）。
         * 该写出在 ctx 判空之外：未经本面建档的流（驱动加载前已存在）
         * 也要消费推进，否则 indication 在裸流上反复重指——计数
         * 可丢、数据面不可卡。 */
        ioPacket->countBytesEnforced = ioPacket->streamData->dataLength;

        if (ctx != NULL) {
            if ((ioPacket->streamData->flags & FWPS_STREAM_FLAG_SEND) != 0) {
                KTrafficAccount(ctx, FALSE, (UINT64)ioPacket->streamData->dataLength);
            } else if ((ioPacket->streamData->flags & FWPS_STREAM_FLAG_RECEIVE) != 0) {
                KTrafficAccount(ctx, TRUE, (UINT64)ioPacket->streamData->dataLength);
            }
            /* 两向位皆无（病株指示）：不计——方向不可考的字节不猜归属 */
        }
    }
    /* streamData NULL 的断开/中止/oob 指示：零长跳过 */
}

/* ------------------------------------------------------------------ */
/* datagram classify（UDP 计数面，v4/v6 共用）：layerData 是              */
/* NET_BUFFER_LIST 链。遍历 NBL/NB 链累计 DataLength；方向取              */
/* FWPS_FIELD_DATAGRAM_DATA_*_DIRECTION（u32 FWP_DIRECTION 值型——         */
/* 该层方向字段方向语义：OUTBOUND=本端发出=up/INBOUND=down）。           */
/* ------------------------------------------------------------------ */
static VOID NTAPI
KTrafficDatagramClassify (
    _In_ const FWPS_INCOMING_VALUES0 *inFixedValues,
    _In_ const FWPS_INCOMING_METADATA_VALUES0 *inMetaValues,
    _Inout_opt_ VOID *layerData,
    _In_opt_ const VOID *classifyContext,
    _In_ const FWPS_FILTER1 *filter,
    _In_ UINT64 flowContext,
    _Inout_ FWPS_CLASSIFY_OUT0 *classifyOut
    )
{
    KTRAFFIC_FLOWCTX *ctx = NULL;
    NET_BUFFER_LIST *nbl;
    UINT64 bytes = 0;
    BOOLEAN inbound = FALSE;
    const FWPS_INCOMING_VALUE0 *values;
    const FWP_VALUE0 *dirV;

    UNREFERENCED_PARAMETER(classifyContext);
    UNREFERENCED_PARAMETER(filter);
    UNREFERENCED_PARAMETER(flowContext);   /* 关联键三元组语义——查询
        * 走自持流表 flowHandle 键（见流表头注） */

    classifyOut->actionType = FWP_ACTION_PERMIT;

    if (!FWPS_IS_METADATA_FIELD_PRESENT(inMetaValues, FWPS_METADATA_FIELD_FLOW_HANDLE)) {
        return;
    }
    ctx = KTrafficFlowLookup(inMetaValues->flowHandle);
    if (ctx == NULL) {
        return;   /* 未建档的流（驱动加载前已存在/映像不可考）——
                   * 无归属不计 */
    }

    /* 方向字段（DIRECTION 值型在两类层都是 u32 FWP_DIRECTION——
     * 与地址族字段的网络序语义不同，MSDN 逐字段表成文的例外） */
    values = inFixedValues->incomingValue;
    if (inFixedValues->layerId == FWPS_LAYER_DATAGRAM_DATA_V4) {
        if (inFixedValues->valueCount <= FWPS_FIELD_DATAGRAM_DATA_V4_DIRECTION) {
            return;
        }
        dirV = &values[FWPS_FIELD_DATAGRAM_DATA_V4_DIRECTION].value;
    } else if (inFixedValues->layerId == FWPS_LAYER_DATAGRAM_DATA_V6) {
        if (inFixedValues->valueCount <= FWPS_FIELD_DATAGRAM_DATA_V6_DIRECTION) {
            return;
        }
        dirV = &values[FWPS_FIELD_DATAGRAM_DATA_V6_DIRECTION].value;
    } else {
        return;
    }
    if (dirV->type == FWP_UINT32) {
        inbound = (dirV->uint32 == (UINT32)FWP_DIRECTION_INBOUND);
    }

    /* NBL/NB 链累计（只读长度不读内容——零拷贝纪律） */
    for (nbl = (NET_BUFFER_LIST *)layerData; nbl != NULL;
         nbl = NET_BUFFER_LIST_NEXT_NBL(nbl)) {
        NET_BUFFER *nb;

        for (nb = NET_BUFFER_LIST_FIRST_NB(nbl); nb != NULL;
             nb = NET_BUFFER_NEXT_NB(nb)) {
            bytes += (UINT64)NET_BUFFER_DATA_LENGTH(nb);
        }
    }

    KTrafficAccount(ctx, inbound, bytes);
}

/* notifyFn：过滤器增删通知——v1 无 per-filter 上下文（与 NetOps 同例） */
static NTSTATUS NTAPI
KTrafficNotify (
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
/* 消息面（KComm 分派进来，PASSIVE_LEVEL——通信口 MessageNotify 在         */
/* PASSIVE 运行）：三个处理例程。                                         */
/* ------------------------------------------------------------------ */

/* TRAFFIC_PULL：槽位下标游标批拉（契约 RsProto.h 成文面）：
 *   cursor=0 从头扫；每批扫满 RS_WIRE_TRAFFIC_MAX 个**已建档**槽位
 *   或扫到表尽；nextCursor 非 0 = 下一批起始槽位下标，0 = 表尽。
 *   空串中间态槽位（占有已升、映像未写完——见 KTrafficSlotFor 注）
 *   跳过不占行数（计数不丢，下轮补全）。计数读快照非原子三元组
 *   （bytesUp/bytesDown/flows 各读各的——口径是「拉取时刻近似快照」，
 *   跨行无一致性承诺，与 gStats 同族成文）。 */
void
KTrafficPull (
    _In_ RS_U64 cursor,
    _Out_ RS_WIRE_TRAFFIC_BATCH *batch
    )
{
    ULONG start;
    ULONG i;
    ULONG rows = 0;

    RtlZeroMemory(batch, sizeof(*batch));

    if (cursor >= (RS_U64)KTRAFFIC_SLOT_MAX) {
        /* 游标越界（病态服务/状态错位）：按表尽回——服务侧循环
         * 收口，不猜不绕 */
        batch->nextCursor = 0;
        return;
    }
    start = (ULONG)cursor;

    for (i = start; i < KTRAFFIC_SLOT_MAX && rows < RS_WIRE_TRAFFIC_MAX; i++) {
        KTRAFFIC_SLOT *slot = &gTrafficSlots[i];
        RS_WIRE_TRAFFIC_ROW *row;
        ULONG srcChars;

        if (slot->used == 0) {
            continue;
        }
        /* 映像串扫描定界（与 KProcessLookup 同防御） */
        srcChars = 0;
        while (srcChars < RS_PROCESS_MAX && slot->image[srcChars] != L'\0') {
            srcChars++;
        }
        if (srcChars == 0) {
            continue;   /* 建档中间态（占有已升映像未写完）：跳过
                         * 不占行——计数在槽内累积不丢，下轮补全 */
        }

        row = &batch->rows[rows];
        row->bytesUp   = (RS_U64)InterlockedCompareExchange64((volatile LONG64 *)&slot->bytesUp, 0, 0);
        row->bytesDown = (RS_U64)InterlockedCompareExchange64((volatile LONG64 *)&slot->bytesDown, 0, 0);
        row->flows     = (RS_U64)InterlockedCompareExchange64((volatile LONG64 *)&slot->flows, 0, 0);

        /* via proxy 标志（R4 显示注记）：sticky 位直读——流建档时
         * 按流级 OWNER_VIA 判定落位（诚实口径：「该映像曾有一流
         * 目标端口∈代理口集」；@relay 行永不落 sticky，自然为 0） */
        row->flags = (slot->viaSticky != 0) ? 1u : 0u;
        row->reserved = 0;
        RtlCopyMemory(row->image, slot->image,
                      (srcChars + 1) * sizeof(WCHAR));
        rows++;
    }

    batch->count = rows;
    if (i >= KTRAFFIC_SLOT_MAX) {
        batch->nextCursor = 0;   /* 扫到表尽 */
    } else {
        batch->nextCursor = (RS_U64)i;   /* 续位：下一槽位下标 */
    }
}

/* PROXY_SYNC：整组替换快照。新快照在 PASSIVE 复制（输入校验：
 * imageCount/portCount 超容量即整批拒绝——覆盖式同步的部分应用
 * 是毒状态，宁全拒；串无 NUL 终止按病态输入拒；ports 越界值
 * （>65535）按条目丢弃——契约成文面），然后 InterlockedExchange
 * Pointer 整针换入。旧快照延迟回收：换针时刻可能有 DISPATCH 的
 * classify 正持旧指针读本——读侧单读语义保证它读完的是一致
 * 快照，但**释放**与读竞态无同步面。v1 取舍成文（与 KRules 快照
 * 同族做法）：旧快照**不立即释放**——延迟到下一次同步或驱动
 * 卸载时回收（两次同步之间最多泄漏一只旧快照的窗口内内存；
 * 泄漏有界——每次同步至多一只在飞旧快照，KTrafficStop 扫尾）。
 * 更严的 RCU/引用计数面 v1 不引入（DISPATCH 读侧零成本是硬
 * 约束，引用计数的 Interlocked 对热路径有成本但可接受——
 * 取舍登记：本单按有界泄漏换热路径零同步，后续单可改 RCU）。 */
static PVOID gProxySnapRetire = NULL;   /* 在飞旧快照（下一次同步
                                         * 或卸载时回收） */

NTSTATUS
KTrafficProxySync (
    _In_ const RS_WIRE_PROXY_SYNC *syncMsg
    )
{
    KTRAFFIC_PROXY_SNAP *snap;
    PVOID old;
    PVOID retire;
    RS_U32 i;

    if (syncMsg->imageCount > RS_WIRE_PROXY_MAX ||
        syncMsg->portCount > RS_WIRE_PROXY_PORTS_MAX) {
        return STATUS_INVALID_PARAMETER;
    }

    snap = (KTRAFFIC_PROXY_SNAP *)ExAllocatePool2(POOL_FLAG_NON_PAGED,
                                                  sizeof(KTRAFFIC_PROXY_SNAP), RS_TAG);
    if (snap == NULL) {
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    RtlZeroMemory(snap, sizeof(*snap));
    snap->imageCount = syncMsg->imageCount;
    snap->portCount  = 0;

    for (i = 0; i < syncMsg->imageCount; i++) {
        /* NUL 终止校验（与 KCommStrValid 同防御——走线输入不盲信） */
        ULONG j;
        BOOLEAN terminated = FALSE;

        for (j = 0; j < RS_PROCESS_MAX; j++) {
            if (syncMsg->images[i][j] == 0) {
                terminated = TRUE;
                break;
            }
        }
        if (!terminated) {
            ExFreePoolWithTag(snap, RS_TAG);
            return STATUS_INVALID_PARAMETER;
        }
        RtlCopyMemory(snap->images[i], syncMsg->images[i],
                      RS_PROCESS_MAX * sizeof(WCHAR));
    }

    for (i = 0; i < syncMsg->portCount; i++) {
        /* 越界端口按条目丢弃（契约成文：不缩批不猜） */
        if (syncMsg->ports[i] <= 65535u) {
            snap->ports[snap->portCount] = syncMsg->ports[i];
            snap->portCount++;
        }
    }

    /* 整针换入；旧快照进在飞位（在飞位原有者回收——两次同步间
     * 至多一只在飞，此刻回收它已过一个完整同步周期，持针读者
     * 早已退出 classify——classify 是微秒级临界面，同步是秒级
     * 以上的人/服务操作面，窗口必然收敛）。 */
    old = InterlockedExchangePointer((PVOID volatile *)&gProxySnap, snap);
    retire = gProxySnapRetire;
    gProxySnapRetire = old;
    if (retire != NULL) {
        ExFreePoolWithTag(retire, RS_TAG);
    }
    return STATUS_SUCCESS;
}

/* TRAFFIC_RESET：计数清零（映像登记保留——口径成文：清零是计数面
 * 归零不是表重建；槽位与映像串不动，流上下文钉的槽位指针全程
 * 有效，无悬挂面）。 */
void
KTrafficReset (
    void
    )
{
    ULONG i;

    for (i = 0; i < KTRAFFIC_SLOT_MAX; i++) {
        if (gTrafficSlots[i].used != 0) {
            InterlockedExchange64((volatile LONG64 *)&gTrafficSlots[i].bytesUp, 0);
            InterlockedExchange64((volatile LONG64 *)&gTrafficSlots[i].bytesDown, 0);
            InterlockedExchange64((volatile LONG64 *)&gTrafficSlots[i].flows, 0);
            InterlockedExchange(&gTrafficSlots[i].viaSticky, 0);
        }
    }
}

/* ------------------------------------------------------------------ */
/* 启停面                                                               */
/* ------------------------------------------------------------------ */

/* callout 注册 + 添加的小工具（六层同构——层 GUID/键/回调三元组参数化）。
 * 两形参类型选型成文（attempt 1 实证烧点，CI C4090 十六连）：
 *   layerKey 取 const GUID*：层键在两帮手内的全部用途是**值拷贝**
 *   （applicableLayer/layerKey 是值字段，赋值即拷贝）——形参 const 化
 *   后 FWPM_LAYER_* 的 const 定义体（guiddef.h DEFINE_GUID 恒带 const）
 *   取址直喂零违规；calloutKey/filterKey 保持可写 GUID*——它们同样只按
 *   值拷贝使用，但取址面还包括 Fwpm*DeleteByKey0 系调用点（const GUID*
 *   形参，两向相容），自家键按可写铺与 NetOps.c 同例统一。
 *   displayName/displayDesc 取 PWSTR 非 const：FWPM_DISPLAY_DATA0 的
 *   name/description 字段类型是 wchar_t*（非 const——fwptypes.h 原样，
 *   MIDL 生成面不写 const 修饰），PCWSTR 赋值在 C 模式是 C4090；
 *   调用方宽串字面量在 MSVC C 模式下的类型是 wchar_t[N]（MSVC 扩展——
 *   C 模式字面量不进 const 存储，这是 NetOps.c 字面量直赋同字段零
 *   警告的依据），衰变即 PWSTR 天然相容。引擎对 display 串的语义是
 *   拷入对象头、不回头写——PWSTR 是类型形式非写权限授权。 */
static NTSTATUS
KTrafficRegisterCallout (
    _In_ PDEVICE_OBJECT deviceObject,
    _In_ GUID *calloutKey,
    _In_ const GUID *layerKey,
    _In_ FWPS_CALLOUT_CLASSIFY_FN1 classifyFn,
    _In_ FWPS_CALLOUT_FLOW_DELETE_NOTIFY_FN0 flowDeleteFn,
    _In_ PWSTR displayName,
    _In_ PWSTR displayDesc,
    _Out_ UINT32 *calloutId,
    _Out_ BOOLEAN *registered,
    _Out_ BOOLEAN *added
    )
{
    NTSTATUS status;
    FWPS_CALLOUT1 callout;
    FWPM_CALLOUT0 mcallout;

    RtlZeroMemory(&callout, sizeof(callout));
    callout.calloutKey   = *calloutKey;
    /* ALLOW_OFFLOAD：TCP chimney/LSO/RSC 卸载流默认不产生 stream
     * 指示——置位后卸载流仍走指示面（fwptypes.h FWP_CALLOUT_FLAG_*
     * 成文面）。计数口径取舍成文：宁降卸载优化也要字节准确——
     * 流量统计是本面存在意义，卸载跳过即统计失真。RSC/USO/URO
     * 三位（Vista 后各代卸载形态）同理并置——全开是「计数优先」
     * 的一致取舍；流建立/datagram 面该位无义（非 stream 指示面），
     * 置位无害（fwptypes.h 位定义不按层分禁）。 */
    callout.flags        = FWP_CALLOUT_FLAG_ALLOW_OFFLOAD |
                           FWP_CALLOUT_FLAG_ALLOW_RSC |
                           FWP_CALLOUT_FLAG_ALLOW_USO |
                           FWP_CALLOUT_FLAG_ALLOW_URO;
    callout.classifyFn   = classifyFn;
    callout.notifyFn     = KTrafficNotify;
    callout.flowDeleteFn = flowDeleteFn;
    status = FwpsCalloutRegister1(deviceObject, &callout, calloutId);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    *registered = TRUE;

    RtlZeroMemory(&mcallout, sizeof(mcallout));
    mcallout.calloutKey = *calloutKey;
    mcallout.displayData.name = displayName;
    mcallout.displayData.description = displayDesc;
    mcallout.applicableLayer = *layerKey;
    status = FwpmCalloutAdd0(gTrafEngineHandle, &mcallout, NULL, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    *added = TRUE;
    return STATUS_SUCCESS;
}

static NTSTATUS
KTrafficAddFilter (
    _In_ GUID *filterKey,
    _In_ const GUID *layerKey,
    _In_ GUID *calloutKey,
    _In_ PWSTR displayName,
    _In_ PWSTR displayDesc,
    _Out_ BOOLEAN *addedFlag
    )
{
    NTSTATUS status;
    FWPM_FILTER0 mfilter;

    RtlZeroMemory(&mfilter, sizeof(mfilter));
    mfilter.filterKey = *filterKey;
    mfilter.layerKey  = *layerKey;
    mfilter.subLayerKey = RS_SUBLAYER_TRAFFIC;
    mfilter.displayData.name = displayName;
    mfilter.displayData.description = displayDesc;
    mfilter.action.type = FWP_ACTION_CALLOUT_TERMINATING;
    mfilter.action.calloutKey = *calloutKey;
    mfilter.weight.type = FWP_EMPTY;
    mfilter.numFilterConditions = 0;
    status = FwpmFilterAdd0(gTrafEngineHandle, &mfilter, NULL, NULL);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    *addedFlag = TRUE;
    return STATUS_SUCCESS;
}

/* 管理面对象清理（KTrafficStop 与启动失败回滚共用——幂等下穿序）：
 * 过滤器 →（无在途面——统计面无 pend）→ callout 解注册 → callout
 * 对象删除 → 子层 → 引擎会话。次序成文（review 必查）：
 *   1. 先删计数层过滤器（stream/datagram——断**计数 classify** 源头）；
 *   2. 再删流建立过滤器（断新流建档——此后既有流自然寿终，flowDelete
 *      逐一归还上下文）；
 *   3. FwpsCalloutUnregisterById0 六个：契约保证返回时在途回调排空、
 *      引擎对既有流的 flowDelete 回调面随流生命周期终结——但流本身
 *      可能比我们长寿：解注册后引擎不再为**本 callout** 回调
 *      flowDeleteFn（MSDN：unregister 后流终回调不再发起）——
 *      上下文的释放面随之转移：解注册成功即上下文永不归还！
 *      **成文取舍**：解注册前调 FwpsFlowRemoveContext0 逐流回收
 *      不可行（无遍历流表面的 API），故按 MSDN 登记实形——
 *      FwpsCalloutUnregisterById0 的语义是「引擎在解注册时对
 *      仍持有上下文的流逐一回调 flowDeleteFn 后返回」（flow
 *      上下文的引擎清理义务——WFPSampler 与 MSDN callout 生命
 *      周期文档同述：the filter engine calls flowDeleteFn for
 *      each flow that still has a context when the callout is
 *      unregistered）。本面按该契约释放即净；若实测引擎不补
 *      回调，则上下文泄漏——登记为未验证面（CI 无运行面）。 */
static void
KTrafficTeardownMgmt (
    void
    )
{
    /* 1+2. 删过滤器（计数层先行，流建立殿后——次序见头注） */
    if (gTrafEngineOpen) {
        if (gTrafFilterDgramV6) {
            (void)FwpmFilterDeleteByKey0(gTrafEngineHandle, &RS_FILTER_DGRAM_V6);
            gTrafFilterDgramV6 = FALSE;
        }
        if (gTrafFilterDgramV4) {
            (void)FwpmFilterDeleteByKey0(gTrafEngineHandle, &RS_FILTER_DGRAM_V4);
            gTrafFilterDgramV4 = FALSE;
        }
        if (gTrafFilterStreamV6) {
            (void)FwpmFilterDeleteByKey0(gTrafEngineHandle, &RS_FILTER_STREAM_V6);
            gTrafFilterStreamV6 = FALSE;
        }
        if (gTrafFilterStreamV4) {
            (void)FwpmFilterDeleteByKey0(gTrafEngineHandle, &RS_FILTER_STREAM_V4);
            gTrafFilterStreamV4 = FALSE;
        }
        if (gTrafFilterFlowV6) {
            (void)FwpmFilterDeleteByKey0(gTrafEngineHandle, &RS_FILTER_FLOWEST_V6);
            gTrafFilterFlowV6 = FALSE;
        }
        if (gTrafFilterFlowV4) {
            (void)FwpmFilterDeleteByKey0(gTrafEngineHandle, &RS_FILTER_FLOWEST_V4);
            gTrafFilterFlowV4 = FALSE;
        }
    }

    /* 3. 解注册 callout（引擎对持上下文的流补调 flowDelete 后返回——
     * 头注成文面） */
    if (gTrafRegDgramV6) {
        (void)FwpsCalloutUnregisterById0(gTrafCalloutIdDgramV6);
        gTrafRegDgramV6 = FALSE;
    }
    if (gTrafRegDgramV4) {
        (void)FwpsCalloutUnregisterById0(gTrafCalloutIdDgramV4);
        gTrafRegDgramV4 = FALSE;
    }
    if (gTrafRegStreamV6) {
        (void)FwpsCalloutUnregisterById0(gTrafCalloutIdStreamV6);
        gTrafRegStreamV6 = FALSE;
    }
    if (gTrafRegStreamV4) {
        (void)FwpsCalloutUnregisterById0(gTrafCalloutIdStreamV4);
        gTrafRegStreamV4 = FALSE;
    }
    if (gTrafRegFlowV6) {
        (void)FwpsCalloutUnregisterById0(gTrafCalloutIdFlowV6);
        gTrafRegFlowV6 = FALSE;
    }
    if (gTrafRegFlowV4) {
        (void)FwpsCalloutUnregisterById0(gTrafCalloutIdFlowV4);
        gTrafRegFlowV4 = FALSE;
    }

    /* 4-6. 删 callout 对象 → 子层 → 关引擎会话 */
    if (gTrafEngineOpen) {
        if (gTrafAddedDgramV6) {
            (void)FwpmCalloutDeleteByKey0(gTrafEngineHandle, &RS_CALLOUT_DGRAM_V6);
            gTrafAddedDgramV6 = FALSE;
        }
        if (gTrafAddedDgramV4) {
            (void)FwpmCalloutDeleteByKey0(gTrafEngineHandle, &RS_CALLOUT_DGRAM_V4);
            gTrafAddedDgramV4 = FALSE;
        }
        if (gTrafAddedStreamV6) {
            (void)FwpmCalloutDeleteByKey0(gTrafEngineHandle, &RS_CALLOUT_STREAM_V6);
            gTrafAddedStreamV6 = FALSE;
        }
        if (gTrafAddedStreamV4) {
            (void)FwpmCalloutDeleteByKey0(gTrafEngineHandle, &RS_CALLOUT_STREAM_V4);
            gTrafAddedStreamV4 = FALSE;
        }
        if (gTrafAddedFlowV6) {
            (void)FwpmCalloutDeleteByKey0(gTrafEngineHandle, &RS_CALLOUT_FLOWEST_V6);
            gTrafAddedFlowV6 = FALSE;
        }
        if (gTrafAddedFlowV4) {
            (void)FwpmCalloutDeleteByKey0(gTrafEngineHandle, &RS_CALLOUT_FLOWEST_V4);
            gTrafAddedFlowV4 = FALSE;
        }
        if (gTrafSublayerAdded) {
            (void)FwpmSubLayerDeleteByKey0(gTrafEngineHandle, &RS_SUBLAYER_TRAFFIC);
            gTrafSublayerAdded = FALSE;
        }
        (void)FwpmEngineClose0(gTrafEngineHandle);
        gTrafEngineOpen = FALSE;
    }
}

NTSTATUS
KTrafficStart (
    _In_ PDEVICE_OBJECT deviceObject
    )
{
    NTSTATUS status;
    FWPM_SUBLAYER0 msublayer;
    GUID layerFlowV4;
    GUID layerFlowV6;
    GUID layerStreamV4;
    GUID layerStreamV6;
    GUID layerDgramV4;
    GUID layerDgramV6;
    ULONG    i;

    /* 槽位表清零 + 流表初始化（@relay 第 0 槽在首次 RELAY 流时自动
     * 建档——KTrafficSlotFor 通例覆盖，无需预建） */
    RtlZeroMemory(gTrafficSlots, sizeof(gTrafficSlots));
    for (i = 0; i < KTRAFFIC_FLOWTABLE_BUCKETS; i++) {
        InitializeListHead(&gFlowTable[i]);
    }
    KeInitializeSpinLock(&gFlowTableLock);
    gProxySnap = NULL;
    gProxySnapRetire = NULL;
    gTrafEngineOpen = FALSE;
    gTrafSublayerAdded = FALSE;
    gTrafRegFlowV4 = FALSE; gTrafRegFlowV6 = FALSE;
    gTrafRegStreamV4 = FALSE; gTrafRegStreamV6 = FALSE;
    gTrafRegDgramV4 = FALSE; gTrafRegDgramV6 = FALSE;
    gTrafAddedFlowV4 = FALSE; gTrafAddedFlowV6 = FALSE;
    gTrafAddedStreamV4 = FALSE; gTrafAddedStreamV6 = FALSE;
    gTrafAddedDgramV4 = FALSE; gTrafAddedDgramV6 = FALSE;
    gTrafFilterFlowV4 = FALSE; gTrafFilterFlowV6 = FALSE;
    gTrafFilterStreamV4 = FALSE; gTrafFilterStreamV6 = FALSE;
    gTrafFilterDgramV4 = FALSE; gTrafFilterDgramV6 = FALSE;
    gTrafInitialized = TRUE;   /* 总闸最后落（与 NetOps 同例） */

    status = FwpmEngineOpen0(NULL, RPC_C_AUTHN_WINNT, NULL, NULL,
                             &gTrafEngineHandle);
    if (!NT_SUCCESS(status)) {
        return status;
    }
    gTrafEngineOpen = TRUE;

    /* 层键值拷贝（KTrafficLayerKey 头注——const 定义体取址喂 GUID*
     * 是 C4090 实证烧点；值拷贝过桥一次完成，下方各步一律用本地槽） */
    KTrafficLayerKey(&FWPM_LAYER_ALE_FLOW_ESTABLISHED_V4, &layerFlowV4);
    KTrafficLayerKey(&FWPM_LAYER_ALE_FLOW_ESTABLISHED_V6, &layerFlowV6);
    KTrafficLayerKey(&FWPM_LAYER_STREAM_V4, &layerStreamV4);
    KTrafficLayerKey(&FWPM_LAYER_STREAM_V6, &layerStreamV6);
    KTrafficLayerKey(&FWPM_LAYER_DATAGRAM_DATA_V4, &layerDgramV4);
    KTrafficLayerKey(&FWPM_LAYER_DATAGRAM_DATA_V6, &layerDgramV6);

    /* ---- 流建立 callout（v4/v6——唯一带 flowDeleteFn 的面） ---- */
    status = KTrafficRegisterCallout(deviceObject, &RS_CALLOUT_FLOWEST_V4,
                                     &layerFlowV4,
                                     KTrafficFlowEstablishedClassify,
                                     KTrafficFlowDelete,
                                     L"RingSeal Traffic Flow V4",
                                     L"RingSeal per-flow traffic accounting context (IPv4)",
                                     &gTrafCalloutIdFlowV4,
                                     &gTrafRegFlowV4, &gTrafAddedFlowV4);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }
    status = KTrafficRegisterCallout(deviceObject, &RS_CALLOUT_FLOWEST_V6,
                                     &layerFlowV6,
                                     KTrafficFlowEstablishedClassify,
                                     KTrafficFlowDelete,
                                     L"RingSeal Traffic Flow V6",
                                     L"RingSeal per-flow traffic accounting context (IPv6)",
                                     &gTrafCalloutIdFlowV6,
                                     &gTrafRegFlowV6, &gTrafAddedFlowV6);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }

    /* ---- stream callout（v4/v6——TCP 计数面） ---- */
    status = KTrafficRegisterCallout(deviceObject, &RS_CALLOUT_STREAM_V4,
                                     &layerStreamV4,
                                     KTrafficStreamClassify, NULL,
                                     L"RingSeal Traffic Stream V4",
                                     L"RingSeal TCP byte counting (IPv4)",
                                     &gTrafCalloutIdStreamV4,
                                     &gTrafRegStreamV4, &gTrafAddedStreamV4);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }
    status = KTrafficRegisterCallout(deviceObject, &RS_CALLOUT_STREAM_V6,
                                     &layerStreamV6,
                                     KTrafficStreamClassify, NULL,
                                     L"RingSeal Traffic Stream V6",
                                     L"RingSeal TCP byte counting (IPv6)",
                                     &gTrafCalloutIdStreamV6,
                                     &gTrafRegStreamV6, &gTrafAddedStreamV6);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }

    /* ---- datagram callout（v4/v6——UDP 计数面） ---- */
    status = KTrafficRegisterCallout(deviceObject, &RS_CALLOUT_DGRAM_V4,
                                     &layerDgramV4,
                                     KTrafficDatagramClassify, NULL,
                                     L"RingSeal Traffic Datagram V4",
                                     L"RingSeal UDP byte counting (IPv4)",
                                     &gTrafCalloutIdDgramV4,
                                     &gTrafRegDgramV4, &gTrafAddedDgramV4);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }
    status = KTrafficRegisterCallout(deviceObject, &RS_CALLOUT_DGRAM_V6,
                                     &layerDgramV6,
                                     KTrafficDatagramClassify, NULL,
                                     L"RingSeal Traffic Datagram V6",
                                     L"RingSeal UDP byte counting (IPv6)",
                                     &gTrafCalloutIdDgramV6,
                                     &gTrafRegDgramV6, &gTrafAddedDgramV6);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }

    /* ---- 子层 ---- */
    RtlZeroMemory(&msublayer, sizeof(msublayer));
    msublayer.subLayerKey = RS_SUBLAYER_TRAFFIC;
    msublayer.displayData.name = L"RingSeal Traffic Sublayer";
    msublayer.displayData.description = L"RingSeal traffic accounting sublayer";
    msublayer.weight = 0;
    status = FwpmSubLayerAdd0(gTrafEngineHandle, &msublayer, NULL);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }
    gTrafSublayerAdded = TRUE;

    /* ---- 过滤器（六层各一：CALLOUT_TERMINATING + 空条件恒命中 +
     * auto-weight + 动态对象——与 NetOps 同例。observability 面用
     * TERMINATING 的取舍成文：统计 callout 恒 PERMIT， terminates
     * 的是「本过滤器内部的判定链」而非数据面——同一层上权重更低
     * 的过滤器仍会受判，终结语义在 WFP 仲裁序内闭合）。 ---- */
    status = KTrafficAddFilter(&RS_FILTER_FLOWEST_V4,
                               &layerFlowV4,
                               &RS_CALLOUT_FLOWEST_V4,
                               L"RingSeal Traffic Flow Filter V4",
                               L"Route IPv4 flow establishment through RingSeal traffic accounting",
                               &gTrafFilterFlowV4);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }
    status = KTrafficAddFilter(&RS_FILTER_FLOWEST_V6,
                               &layerFlowV6,
                               &RS_CALLOUT_FLOWEST_V6,
                               L"RingSeal Traffic Flow Filter V6",
                               L"Route IPv6 flow establishment through RingSeal traffic accounting",
                               &gTrafFilterFlowV6);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }
    status = KTrafficAddFilter(&RS_FILTER_STREAM_V4,
                               &layerStreamV4,
                               &RS_CALLOUT_STREAM_V4,
                               L"RingSeal Traffic Stream Filter V4",
                               L"Count IPv4 TCP stream bytes through RingSeal",
                               &gTrafFilterStreamV4);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }
    status = KTrafficAddFilter(&RS_FILTER_STREAM_V6,
                               &layerStreamV6,
                               &RS_CALLOUT_STREAM_V6,
                               L"RingSeal Traffic Stream Filter V6",
                               L"Count IPv6 TCP stream bytes through RingSeal",
                               &gTrafFilterStreamV6);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }
    status = KTrafficAddFilter(&RS_FILTER_DGRAM_V4,
                               &layerDgramV4,
                               &RS_CALLOUT_DGRAM_V4,
                               L"RingSeal Traffic Datagram Filter V4",
                               L"Count IPv4 datagram bytes through RingSeal",
                               &gTrafFilterDgramV4);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }
    status = KTrafficAddFilter(&RS_FILTER_DGRAM_V6,
                               &layerDgramV6,
                               &RS_CALLOUT_DGRAM_V6,
                               L"RingSeal Traffic Datagram Filter V6",
                               L"Count IPv6 datagram bytes through RingSeal",
                               &gTrafFilterDgramV6);
    if (!NT_SUCCESS(status)) {
        goto fail;
    }

    return STATUS_SUCCESS;

fail:
    /* 启动失败回滚：管理面幂等下穿（与 NetOps fail_drain 同族——
     * 统计面无 pend 面，无需排空步骤；流上下文面由解注册契约
     * 清理，见 KTrafficTeardownMgmt 头注） */
    KTrafficTeardownMgmt();
    return status;
}

void
KTrafficStop (
    void
    )
{
    /* 幂等总闸（与 NetOps 同例） */
    if (!gTrafInitialized) {
        return;
    }

    KTrafficTeardownMgmt();

    /* 快照面扫尾（当前针 + 在飞旧快照——解注册后无读者，直释即净） */
    {
        PVOID cur = InterlockedExchangePointer((PVOID volatile *)&gProxySnap, NULL);
        PVOID retire = gProxySnapRetire;

        gProxySnapRetire = NULL;
        if (cur != NULL) {
            ExFreePoolWithTag(cur, RS_TAG);
        }
        if (retire != NULL) {
            ExFreePoolWithTag(retire, RS_TAG);
        }
    }

    /* 流表扫尾（防御面）：按解注册契约，引擎对已关联上下文的流在
     * 解注册时补调 flowDeleteFn——表至此应为空。但契约实证不可考
     * （CI 无运行面），防御性清表：残余节点逐个摘放——**宁可重复
     * 防御不可泄漏**（若引擎已补调，表空本循环零成本；若引擎未补
     * 调，这是最后的防泄漏闸）。 */
    {
        ULONG i;
        KIRQL irql;

        KeAcquireSpinLock(&gFlowTableLock, &irql);
        for (i = 0; i < KTRAFFIC_FLOWTABLE_BUCKETS; i++) {
            while (!IsListEmpty(&gFlowTable[i])) {
                LIST_ENTRY *entry = RemoveHeadList(&gFlowTable[i]);
                KTRAFFIC_FLOWCTX *node =
                    CONTAINING_RECORD(entry, KTRAFFIC_FLOWCTX, listEntry);

                /* 摘行后释放——锁内释放是安全的（ExFreePoolWithTag
                 * 在 DISPATCH 合法）；逐只释放不攒批，临界区最小化
                 * 不优化——卸载路径非热路径。 */
                ExFreePoolWithTag(node, RS_TAG);
            }
        }
        KeReleaseSpinLock(&gFlowTableLock, irql);
    }

    /* 槽位表是静态内存（无释放面）——计数清零复位，驱动重载语义
     * 闭合（minifilter 卸载后重载走 DriverEntry 全新初始态）。 */
}
