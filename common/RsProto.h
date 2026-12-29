/*
 * RsProto.h — RingSeal 跨内核/用户态契约层（一次定形，字段只加不改不删）。
 *
 * 同时被两侧编译：
 *   - 内核（driver/，C）：包含本头前先 #define RS_KERNEL 并包含 <fltKernel.h>；
 *     基础类型取 WDK 原生 typedef。
 *   - 用户态 service/（C）与 popup/ gui/ ui-base/（C++17）：直接包含；
 *     基础类型取 <stdint.h> 固定宽度类型 + 自定 WCHAR（见下）。
 *
 * 类型映射（两态二进制一致的前提）：
 *   用户态          内核(WDK)      宽度
 *   uint8_t   —     UCHAR          8
 *   uint16_t  —     USHORT         16
 *   uint32_t  —     ULONG          32
 *   uint64_t  —     ULONG64        64
 *   WCHAR     —     WCHAR          16（Windows 宽字符）
 * WCHAR 在用户态定义为 unsigned short（而非 wchar_t）：MSVC 的 wchar_t
 * 虽是 16 位，但 gcc/clang 用户态是 32 位——结构布局一致性由固定 16 位
 * 保证，不依赖编译器内建类型。
 *
 * 铁律：只用固定宽度类型与宽字符，零运行库依赖；结构内层最大标量 8 字节
 * 对齐 → 两态单一布局；新增字段只能追加在结构尾部或占用 reserved 槽位，
 * 不许改名/删除/换语义。
 *
 * 本头还是两条管道的行协议契约成文处（见文件尾部 UI 管道一节）——
 * 服务单 #5 与主界面单 #10 两端照它实现。
 */

#ifndef RS_PROTO_H
#define RS_PROTO_H

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* 基础类型                                                           */
/* ------------------------------------------------------------------ */
#ifdef RS_KERNEL

/* WDK 头已先包含：UCHAR/USHORT/ULONG/ULONG64/WCHAR 用原生 typedef。 */
typedef UCHAR    RS_U8;
typedef USHORT   RS_U16;
typedef ULONG    RS_U32;
typedef ULONG64  RS_U64;
typedef WCHAR    RS_WCHAR;

#else

#include <stdint.h>

typedef uint8_t  RS_U8;
typedef uint16_t RS_U16;
typedef uint32_t RS_U32;
typedef uint64_t RS_U64;
typedef uint16_t RS_WCHAR; /* Windows 宽字符语义：恒 16 位，见头注 */

#endif

/* ------------------------------------------------------------------ */
/* 动作 / 类别 / 文件操作 / 弹框六决策                                */
/* ------------------------------------------------------------------ */
#define RS_ACTION_ALLOW 0u
#define RS_ACTION_BLOCK 1u
#define RS_ACTION_ASK   2u

#define RS_KIND_FILE 0u
#define RS_KIND_NET  1u

#define RS_FILEOP_READ   1u
#define RS_FILEOP_WRITE  2u
#define RS_FILEOP_MODIFY 3u

/* 弹框一次待决访问的六种选择（popup → 服务回执） */
#define RS_DEC_ALLOW_ONCE   1u  /* 放行本次                       */
#define RS_DEC_BLOCK_ONCE   2u  /* 禁止本次                       */
#define RS_DEC_ALLOW_ALL    3u  /* 放行此软件全部（落规则）        */
#define RS_DEC_BLOCK_ALL    4u  /* 禁止此软件全部（落规则）        */
#define RS_DEC_ALLOW_TARGET 5u  /* 仅允许此目标（落规则）          */
#define RS_DEC_BLOCK_TARGET 6u  /* 永久禁止此目标（落规则）        */

/* ------------------------------------------------------------------ */
/* 容量（RS_WCHAR 数，含 NUL 终止；两态一致）                          */
/* ------------------------------------------------------------------ */
#define RS_PROCESS_MAX 512u
#define RS_TARGET_MAX  512u

/* 规则匹配标志（内核侧经 RS_WIRE_RULE.flags 走线） */
#define RS_RULE_PREFIX   0x1u  /* 目标前缀匹配（目录树；目标串以 '\\' 结尾） */
#define RS_RULE_WILDCARD 0x2u  /* 目标 "*" 通配该类别一切                      */
#define RS_RULE_MAX      4096u /* 规则表上限                                  */

/* 发起链每进程层数上界（issue #27）：进程创建回调沿父 PID 上溯祖先
 * 映像链，最多 RS_KCHAIN_MAX 层；更深截断（不因截断失败），链断在
 * 可考处按断点为止成文——见 KProcess.c 头注。 */
#define RS_KCHAIN_MAX 4u

/* ------------------------------------------------------------------ */
/* 消息类型                                                           */
/* ------------------------------------------------------------------ */
/* 内核 → 服务：待决询问（通信口 \RingSealPort，内核 port 名） */
#define RS_MSG_ASK_FILE 1u
#define RS_MSG_ASK_NET  2u
/* 服务 → 内核 */
#define RS_MSG_LOG_PULL    3u  /* 拉日志批（游标在消息体 serial 位）   */
#define RS_MSG_RULES_SET   4u  /* 追加一批规则（≤ RS_WIRE_RULES_MAX）  */
#define RS_MSG_RULES_DEL   5u  /* 按序号删除一条                        */
#define RS_MSG_RULES_STATS 6u  /* 查询统计                              */
#define RS_MSG_RULES_CLEAR 7u  /* 清空（全量同步的第一步）              */
/* issue #27 追加（流量统计面；服务 → 内核） */
#define RS_MSG_TRAFFIC_PULL  8u  /* 拉流量批（游标在消息体，见
                                     RS_WIRE_TRAFFIC_BATCH 段头注）   */
#define RS_MSG_PROXY_SYNC    9u  /* 代理进程集+端口集全量同步（覆盖式
                                     快照，整批替换内核侧旧名单）       */
#define RS_MSG_TRAFFIC_RESET 10u /* 内核侧流量计数清零（v1 从服务起算
                                     的累计口径——见段头注）           */

/* 驱动通信口与两条用户态管道（服务 ↔ 弹框、服务 ↔ 主界面）。
 * 以窄串字面量成文——L"" 宽字面量在 gcc 用户态是 32 位 wchar_t、
 * 违背固定宽度铁律；消费侧按各自平台 widestring 化：
 *   内核 driver/：RTL_CONSTANT_STRING 手工铺 16 位码点；
 *   用户态 Win32：ASCII 域零扩展（MultiByteToWideChar 或手工）。
 * 三个名字均为纯 ASCII，零扩展无损。 */
#define RS_PORT_NAME       "\\RingSealPort"
#define RS_POPUP_PIPE_NAME "\\\\.\\pipe\\RingSealPopup"
#define RS_UI_PIPE_NAME    "\\\\.\\pipe\\RingSealUi"

/* ------------------------------------------------------------------ */
/* 内核 → 服务：待决询问 RS_KERNEL_ASK                                 */
/*   kind=FILE 时 access = 线程 DesiredAccess；op = RS_FILEOP_*；      */
/*     target = 规范化路径。                                           */
/*   kind=NET  时 access = 远端端口；target = "ip:port"。              */
/*   serial：本待决的序号，回执原样带回。                              */
/* ------------------------------------------------------------------ */
typedef struct RS_KERNEL_ASK {
    RS_U32 msgType;    /* RS_MSG_ASK_FILE / RS_MSG_ASK_NET */
    RS_U64 serial;
    RS_U32 kind;       /* RS_KIND_FILE / RS_KIND_NET */
    RS_U32 op;         /* 文件操作 RS_FILEOP_*；网络保留 0 */
    RS_U64 access;     /* 文件=DesiredAccess；网络=远端端口 */
    RS_U32 reserved;
    RS_U32 processId;
    RS_WCHAR process[RS_PROCESS_MAX]; /* 进程映像全路径（NUL 终止） */
    RS_WCHAR target[RS_TARGET_MAX];   /* 文件=规范化路径；网络="ip:port" */
} RS_KERNEL_ASK;

/* 服务 → 内核：待决回执（serial 对应原询问）
 * decision 槽的实装语义（issue #3 驱动落地，issue #5 服务对齐）：直送
 * 弹框六决策 RS_DEC_*——ALLOW_ONCE/BLOCK_ONCE 与 RS_ACTION_* 两域 1/2
 * 同值相容，3–6 的常驻形由内核 file 面消费落规则（KCommAsk 头注成文）。
 * 本注释是 issue #2 契约旧文的修订文：字段未动（只加不改不删不破），
 * 语义以 issue #3 实装为准。net 面（后续单）如须收缩到契约二值，
 * 由服务按 kind 分流折叠。 */
typedef struct RS_KERNEL_REPLY {
    RS_U64 serial;
    RS_U32 decision;   /* RS_DEC_* 六决策（实装语义见上注） */
    RS_U32 reserved;
} RS_KERNEL_REPLY;

/* ------------------------------------------------------------------ */
/* 服务 → 内核：规则走线 RS_WIRE_RULE                                  */
/*   flags 取 RS_RULE_PREFIX / RS_RULE_WILDCARD（与 RsRules.h 同值）。 */
/*   单批 ≤ RS_WIRE_RULES_MAX 条；全量同步 = CLEAR 后分批 SET。        */
/*   serial：规则序号（SET 时由服务分配；DEL 指定删除对象）。          */
/* ------------------------------------------------------------------ */
#define RS_WIRE_RULES_MAX 32u

typedef struct RS_WIRE_RULE {
    RS_U32 action;     /* RS_ACTION_ALLOW / RS_ACTION_BLOCK */
    RS_U32 kind;       /* RS_KIND_FILE / RS_KIND_NET */
    RS_U32 flags;      /* 0 / RS_RULE_PREFIX / RS_RULE_WILDCARD */
    RS_U32 reserved;
    RS_U64 serial;
    RS_WCHAR process[RS_PROCESS_MAX];
    RS_WCHAR target[RS_TARGET_MAX];
} RS_WIRE_RULE;

/* ------------------------------------------------------------------ */
/* 内核 → 服务：日志 RS_KERNEL_LOG / 批 RS_LOG_BATCH                   */
/*   serial 单调递增，即拉取游标；time 为 KeQueryInterruptTime         */
/*   的 100ns 计数（服务侧换算墙钟）。批拉取：服务发 RS_MSG_LOG_PULL   */
/*   （消息体带游标），内核回 RS_LOG_BATCH；nextCursor 为下一游标。    */
/* ------------------------------------------------------------------ */
typedef struct RS_KERNEL_LOG {
    RS_U64 serial;
    RS_U64 time;       /* KeQueryInterruptTime，100ns 单位 */
    RS_U32 processId;
    RS_U32 kind;       /* RS_KIND_FILE / RS_KIND_NET */
    RS_U32 op;         /* 文件 RS_FILEOP_*；网络 0 */
    RS_U32 action;     /* 实际执行的动作 RS_ACTION_ALLOW / RS_ACTION_BLOCK */
    RS_U32 reserved;
    RS_WCHAR process[RS_PROCESS_MAX];
    RS_WCHAR target[RS_TARGET_MAX];
} RS_KERNEL_LOG;

#define RS_LOG_BATCH_MAX 16u

typedef struct RS_LOG_BATCH {
    RS_U64 nextCursor;
    RS_U32 count;      /* ≤ RS_LOG_BATCH_MAX */
    RS_U32 reserved;
    RS_KERNEL_LOG entries[RS_LOG_BATCH_MAX];
} RS_LOG_BATCH;

/* ------------------------------------------------------------------ */
/* 统计 RS_WIRE_STATS（RULES_STATS 的应答体）                          */
/* ------------------------------------------------------------------ */
typedef struct RS_WIRE_STATS {
    RS_U64 fileAsks;
    RS_U64 fileBlocked;
    RS_U64 netAsks;
    RS_U64 netBlocked;
    RS_U64 rulesCount;
    RS_U64 reserved;
} RS_WIRE_STATS;

/* ------------------------------------------------------------------ */
/* 流量统计走线（issue #27；契约只加不改不删）                            */
/*                                                                      */
/* 语义成文（取舍登记处）：                                              */
/*   - 代理进程集匹配按映像路径末段（映像名）忽略大小写——与内核          */
/*     RsIsSystemBypass 同语义；名单项是纯映像名（clash.exe 等）。        */
/*     RS_WIRE_PROXY_SYNC.images 按全路径或纯映像名给均可（匹配面取      */
/*     末段），v1 服务侧给全路径。                                       */
/*   - @relay 桶既不摊给应用也不隐藏：独立行出现在导出批里，映像名即      */
/*     保留名 RS_TRAFFIC_RELAY_NAME。保留名与真实映像名理论上可撞车      */
/*     （Windows 文件名允许 '@'），撞车即同桶合并——病态输入可接受。      */
/*   - 计数从驱动加载（或最近一次 TRAFFIC_RESET）起累计：v1 无跨重启      */
/*     持久层，RESET 清零后从头累计；这是 issue 成文的「从服务起算」      */
/*     口径（服务上线后发 RESET 定基准）。                                */
/*   - TRAFFIC_PULL 游标是内核侧槽位表下标：0=从头开始；nextCursor=      */
/*     下一批起始槽位下标；表尽回 0（服务侧循环拉取直到收到 0；一轮      */
/*     完整导出后重新从 0 起）。游标与 LOG_PULL 的 serial 游标不同形       */
/*     ——槽位表是键值面非环面，下标即持久位点，无「游标锁死」问题。      */
/* ------------------------------------------------------------------ */
#define RS_WIRE_PROXY_MAX       8u    /* 代理进程集单批上限 */
#define RS_WIRE_PROXY_PORTS_MAX 16u   /* 代理端口集单批上限 */
#define RS_WIRE_TRAFFIC_MAX     32u   /* 流量批单批行数上限 */

/* 归账桶取值（rs_traffic_bucket 返回域；真值表锁 tests/test_traffic.c）*/
#define RS_TRAFFIC_BUCKET_SKIP      0u  /* 不计：代理回环腿（防双计） */
#define RS_TRAFFIC_BUCKET_OWNER     1u  /* 计属主映像 */
#define RS_TRAFFIC_BUCKET_OWNER_VIA 2u  /* 计属主映像 + via proxy 标志 */
#define RS_TRAFFIC_BUCKET_RELAY     3u  /* 计独立 @relay 桶 */

/* 代理重发 WAN 流量的归账保留名：窄串成文（契约铁律——宽字面量两态
 * 宽度不一），消费侧各自零扩展成宽串（三个字符全 ASCII 无损）。 */
#define RS_TRAFFIC_RELAY_NAME "@relay"

/* 归账导出行：一映像一桶一行（诚实原则——不折叠同映像不同路径的
 * 行数，也不把 @relay 摊进任何应用行）。 */
typedef struct RS_WIRE_TRAFFIC_ROW {
    RS_U64 bytesUp;
    RS_U64 bytesDown;
    RS_U64 flows;
    RS_U32 flags;      /* 位 0 = via proxy（R4 显示标注）；其余 0 */
    RS_U32 reserved;
    RS_WCHAR image[RS_PROCESS_MAX]; /* 映像全路径或 @relay（NUL 终止） */
} RS_WIRE_TRAFFIC_ROW;

/* TRAFFIC_PULL 的应答体：批 ≤ RS_WIRE_TRAFFIC_MAX 行。 */
typedef struct RS_WIRE_TRAFFIC_BATCH {
    RS_U64 nextCursor; /* 0 = 表尽（或表空）；否则下一批起始槽位 */
    RS_U32 count;      /* ≤ RS_WIRE_TRAFFIC_MAX */
    RS_U32 reserved;
    RS_WIRE_TRAFFIC_ROW rows[RS_WIRE_TRAFFIC_MAX];
} RS_WIRE_TRAFFIC_BATCH;

/* PROXY_SYNC 的请求体：全量替换（覆盖式快照）——imageCount/portCount
 * 为 0 即清空代理面（此后一切按无代理计）。ports 值域 0..65535，
 * 越界值内核侧按非法条目丢弃（不缩批不猜）。 */
typedef struct RS_WIRE_PROXY_SYNC {
    RS_U32 imageCount;   /* ≤ RS_WIRE_PROXY_MAX */
    RS_U32 portCount;    /* ≤ RS_WIRE_PROXY_PORTS_MAX */
    RS_WCHAR images[RS_WIRE_PROXY_MAX][RS_PROCESS_MAX]; /* NUL 终止 */
    RS_U32 ports[RS_WIRE_PROXY_PORTS_MAX];
} RS_WIRE_PROXY_SYNC;

/* ------------------------------------------------------------------ */
/* 服务 ↔ 弹框管道 \\.\pipe\RingSealPopup：RS_POP_MESSAGE               */
/*   弹框进程由服务按需拉起；上线先发 REGISTER（msgType=1）注册自身    */
/*   就绪；服务派发 ASK（msgType=2，内嵌 RS_KERNEL_ASK）；弹框回       */
/*   DECISION（msgType=3，decision 取 RS_DEC_* 六选一，serial 对应）。 */
/*                                                                    */
/*   issue #9 扩展（契约只加不改：msgType 新增两值、结构尾部追加槽位）：*/
/*   CLIP_EVENT（msgType=4，弹框→服务）：常驻钩子宿主上报——键盘事件      */
/*   （剪贴板单消费它判 Ctrl+V）与剪贴板序列变更（写入者进程）；         */
/*   CLIP_MODE（msgType=5，服务→弹框）：剪贴板接管开关通知，clipMode     */
/*   1=接管开（弹框常驻）/0=接管关（退出常驻）——常驻开关的唯一事实源     */
/*   是服务经管道告知，弹框不自行读注册表。                              */
/* ------------------------------------------------------------------ */
#define RS_POP_REGISTER   1u
#define RS_POP_ASK        2u
#define RS_POP_DECISION   3u
#define RS_POP_CLIP_EVENT 4u
#define RS_POP_CLIP_MODE  5u

/* CLIP_EVENT 的 eventKind 取值（弹框→服务方向的事件类别）：
 *   KEY    — WH_KEYBOARD_LL 捕获的一次按键按下；ownerPid=0、
 *            processImage 清零，reserved 低位 = 虚拟键码（VK_*——
 *            剪贴板单消费它判 Ctrl+V 组合，细则归剪贴板单）；
 *   CHANGE — 剪贴板序列号变化；ownerPid = GetClipboardOwner 所属
 *            进程（0=归属不可考），processImage = 其映像全路径
 *            （不可考则清零串）。
 *
 *   issue #6 细则落定（槽位追加，不改既有字段语义）：
 *   - KEY 事件只报判定成立的 Ctrl+V：VK_V 且 Ctrl 按下 且 非
 *     LLMHF_INJECTED 合成键（防软件伪造按键骗放行）——合成键一律
 *     忽略是弹框侧铁律。reserved 低位仍 = VK_V；目标前台进程经
 *     clipTargetPid/clipTarget 槽位随帧携带（服务不反查——按键瞬间
 *     的前台只能由用户会话内的钩子宿主取到）。
 *   - CHANGE 事件在剪贴板含 RingSealClip 标记格式（服务自己的遮蔽
 *     写）时不发——回环抑制在弹框侧，否则遮蔽→上报→再遮蔽死循环。
 *     文本在 RS_CLIP_TEXT_MAX 内时数据本体随帧携带（小数据走管道），
 *     超限或非文本只带写入者元信息（大对象口径，SvcClip 成文）。 */
#define RS_CLIP_EVENT_KEY    1u
#define RS_CLIP_EVENT_CHANGE 2u

/* CLIP_EVENT 文本数据本体上限（RS_WCHAR 数，不含 NUL）——「小数据走
 * 管道」的成文口径：2048 宽字符（4KB）内随帧携带，超出按位图等大
 * 对象同口径处理（只记写入者元信息，不存数据本体）。帧随之 ~8.4KB，
 * 仍是单次 WriteFile 的微秒级小帧（管道缓冲两端都按结构整体尺寸开）。 */
#define RS_CLIP_TEXT_MAX 2048u

typedef struct RS_POP_MESSAGE {
    RS_U32 msgType;    /* RS_POP_REGISTER / RS_POP_ASK / RS_POP_DECISION /
                          RS_POP_CLIP_EVENT / RS_POP_CLIP_MODE */
    RS_U32 decision;   /* DECISION 时取 RS_DEC_*；其余 0 */
    RS_U64 serial;     /* ASK/DECISION 的待决序号 */
    RS_KERNEL_ASK ask; /* ASK 时有效；其余清零 */
    /* ---- 以下 issue #9 追加槽位（只加不改不删）---- */
    RS_U32 clipMode;   /* CLIP_MODE 时 1=接管开/0=接管关；其余 0 */
    RS_U32 ownerPid;   /* CLIP_EVENT+CHANGE 时写入者 pid（0 不可考）；其余 0 */
    RS_U32 eventKind;  /* CLIP_EVENT 时取 RS_CLIP_EVENT_*；其余 0 */
    RS_U32 reserved;   /* CLIP_EVENT+KEY 时低位=虚拟键码；其余保留 0 */
    RS_WCHAR processImage[RS_PROCESS_MAX]; /* CLIP_EVENT+CHANGE 时写入者
                          映像全路径（NUL 终止；不可考清零）；其余清零 */
    /* ---- 以下 issue #6 追加槽位（只加不改不删）---- */
    RS_U32 clipTargetPid; /* CLIP_EVENT+KEY 时 Ctrl+V 目标前台进程 pid
                          （0=不可考——服务端再反查已无意义，前台时刻
                          转瞬即逝）；其余 0 */
    RS_U32 clipFlags;  /* CLIP_EVENT+CHANGE 时位掩：位 0 = 文本本体
                          随帧携带（未置位 = 超限/非文本，只元信息）；
                          其余 0 */
    RS_WCHAR clipTarget[RS_PROCESS_MAX];   /* CLIP_EVENT+KEY 时目标前台
                          进程映像全路径（NUL 终止；不可考清零）；其余清零 */
    RS_WCHAR clipText[RS_CLIP_TEXT_MAX + 1u]; /* CLIP_EVENT+CHANGE 且
                          clipFlags 位 0 置位时剪贴板文本数据本体
                          （NUL 终止；内嵌 NUL 截首段——剪贴板文本的
                          NUL 语义就是终结）；未用清零 */
} RS_POP_MESSAGE;

/* 弹框回执等待上限缺省毫秒数（服务单 #5 成文）：与驱动 AskTimeoutMs
 * 的注册表缺省同义同源。内核等的对象是「服务的 FilterReplyMessage」，服务
 * 等的对象是「弹框的 DECISION」——服务必须保证在内核超时前收口：先到时
 * 按超时处理（回折叠后的 ONCE 决策），两条时钟同源同长即满足该序。
 * 内核侧注册表 AskTimeoutMs 可调；弹框时钟 v1 固定取本缺省——内核
 * 调短 + 弹框固定 = 弹框迟到回执被内核丢弃（服务无害化已处理，见
 * issue #5）；内核调长不破坏时序（服务侧先收口）。 */
#define RS_POPUP_WAIT_TIMEOUT_MS 20000u

/* ------------------------------------------------------------------ */
/* UI 管道 \\.\pipe\RingSealUi 行协议契约（服务单 #5 与主界面单 #10    */
/* 两端照此实现；此处只成文不定义结构——协议是文本行而非二进制块）：    */
/*                                                                    */
/*   传输：UTF-8 文本行，\n 结尾；一行一条请求，响应为多行文本，        */
/*   以单独一行 "END" 为响应终行符。参数 TAB 分隔，空参数为空段。        */
/*   action/kind/flags 的数字取值与本头常量一致（flags 在 RULE_ADD 行   */
/*   内为数字位掩；规则内嵌文本字段（process/target）中的 \t \n 无      */
/*   转义层——v1 按不含两字符的实路径语义成文，含者入不了规则表）。      */
/*                                                                    */
/*   请求词与参数序（issue #5 明定词面）：                              */
/*     STATUS                       → 一行：running<TAB>driverConnected */
/*                                    <TAB>rulesCount<TAB>fileAsks<TAB> */
/*                                    fileBlocked<TAB>netAsks<TAB>      */
/*                                    netBlocked，末行 END              */
/*     RULES                        → 每行一条规则：serial<TAB>action  */
/*                                    <TAB>kind<TAB>process<TAB>target */
/*                                    <TAB>flags，末行 END             */
/*     LOG<TAB>n                    → 最近 n 条（n 缺失/0/非数字按       */
/*                                    默认 50，上限 256；环内不足则全给），*/
/*                                    每行一条：serial<TAB>time<TAB>pid */
/*                                    <TAB>kind<TAB>op<TAB>action<TAB>  */
/*                                    process<TAB>target（字段序同      */
/*                                    RS_KERNEL_LOG 声明序），末行 END； */
/*                                    time 语义注释细化（不改字段不改   */
/*                                    语义——把早已成文的「服务侧换算墙钟」*/
/*                                    落到词面）：Unix epoch 秒（服务   */
/*                                    把内核 KeQueryInterruptTime 的    */
/*                                    100ns 计数换算后上桌——界面的      */
/*                                    「时间」列直接本地格式化即可，    */
/*                                    两端都免再换算）                 */
/*     ALLOW<TAB>file|net<TAB>进程<TAB>目标[TAB>prefix|wildcard]       */
/*     BLOCK<同上> / ASK<同上>      → 增规则：OK 或 ERR<TAB>原因，末行 END */
/*     DEL<TAB>serial               → 删规则：OK 或 ERR，末行 END      */
/*     CLIP<TAB>on|off|status       → 剪贴板接管开关（issue #6 实装：   */
/*                                    on/off 一行 OK 或 ERR<TAB>原因；  */
/*                                    status 一行 1|0（1=接管开），     */
/*                                    末行 END）                        */
/*     CLIP_LOG<TAB>n               → 剪贴板访问记录（issue #40 实装：   */
/*                                    数据源为 SvcClip 的服务侧剪贴板   */
/*                                    事件小环——与内核日志环分立，不动   */
/*                                    SvcLog「svc 事件不进内核环」既     */
/*                                    有语义），n 语义与 LOG 同口径      */
/*                                    （缺失/0/非数字按默认 50，上限     */
/*                                    256；环内不足则全给）。每行一条： */
/*                                    time<TAB>type<TAB>process<TAB>pid */
/*                                    ——time 为 Unix epoch 秒（与 LOG   */
/*                                    同口径：服务侧墙钟化后上桌）；     */
/*                                    type 为 writer（写入者）或 ctrlv  */
/*                                    （用户按键放行粘贴，process/pid    */
/*                                    为粘贴目标进程）；process 为映像  */
/*                                    全路径 UTF-8，不可考时为空段；    */
/*                                    末行 END                          */
/*     CLIP_VIEW                    → 内建剪贴板槽位（issue #40 实装：   */
/*                                    SvcClip 的 8 槽环形）。每行一槽： */
/*                                    idx<TAB>time<TAB>process——idx 为  */
/*                                    环内序位（0 最老，按序递增），    */
/*                                    time 为 Unix epoch 秒（入环时刻   */
/*                                    墙钟），process 为写入者映像全    */
/*                                    路径 UTF-8（不可考为空段）；      */
/*                                    槽位空/未开接管时一行不给、末行   */
/*                                    END。文本本体不上桌——查看面只      */
/*                                    暴露元信息（谁、何时），内容      */
/*                                    不出服务进程边界                  */
/*   未知词 → ERR<TAB>unknown request，末行 END。                       */
/*                                                                    */
/*   初案词面（issue 成文前的设计形，服务未实装，留档备查）：             */
/*     RULE_LIST / RULE_ADD / RULE_DEL / RULE_CLEAR / STATS /          */
/*     LOG_PULL<TAB>cursor / CLIP_GET / CLIP_SET<TAB>0|1               */
/* ------------------------------------------------------------------ */

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* RS_PROTO_H */
