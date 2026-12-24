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

/* 服务 → 内核：待决回执（serial 对应原询问） */
typedef struct RS_KERNEL_REPLY {
    RS_U64 serial;
    RS_U32 decision;   /* RS_ACTION_ALLOW / RS_ACTION_BLOCK（弹框六决策由服务折叠成动作后再回内核） */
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
/* 服务 ↔ 弹框管道 \\.\pipe\RingSealPopup：RS_POP_MESSAGE               */
/*   弹框进程由服务按需拉起；上线先发 REGISTER（msgType=1）注册自身    */
/*   就绪；服务派发 ASK（msgType=2，内嵌 RS_KERNEL_ASK）；弹框回       */
/*   DECISION（msgType=3，decision 取 RS_DEC_* 六选一，serial 对应）。 */
/* ------------------------------------------------------------------ */
#define RS_POP_REGISTER 1u
#define RS_POP_ASK      2u
#define RS_POP_DECISION 3u

typedef struct RS_POP_MESSAGE {
    RS_U32 msgType;    /* RS_POP_REGISTER / RS_POP_ASK / RS_POP_DECISION */
    RS_U32 decision;   /* DECISION 时取 RS_DEC_*；其余 0 */
    RS_U64 serial;     /* ASK/DECISION 的待决序号 */
    RS_KERNEL_ASK ask; /* ASK 时有效；其余清零 */
} RS_POP_MESSAGE;

/* ------------------------------------------------------------------ */
/* UI 管道 \\.\pipe\RingSealUi 行协议契约（服务单 #5 与主界面单 #10    */
/* 两端照此实现；此处只成文不定义结构——协议是文本行而非二进制块）：    */
/*                                                                    */
/*   传输：UTF-8 文本行，\n 结尾；一行一条请求，响应为多行文本，        */
/*   以单独一行 "END" 为响应终行符。                                   */
/*   请求词与参数序（参数 TAB 分隔，空参数为空段）：                    */
/*     RULE_LIST                    → 每行一条规则：serial<TAB>action  */
/*                                    <TAB>kind<TAB>process<TAB>target */
/*                                    <TAB>flags，末行 END             */
/*     RULE_ADD<TAB>action<TAB>kind<TAB>process<TAB>target<TAB>flags   */
/*                                  → OK 或 ERR<TAB>原因，末行 END     */
/*     RULE_DEL<TAB>serial          → OK 或 ERR，末行 END              */
/*     RULE_CLEAR                   → OK，末行 END                     */
/*     STATS                        → fileAsks<TAB>…五段统计，末行 END */
/*     LOG_PULL<TAB>cursor          → 每行一条日志（字段序同           */
/*                                    RS_KERNEL_LOG 声明序），末行 END */
/*     CLIP_GET / CLIP_SET<TAB>0|1  → 剪贴板开关查询/设置，末行 END    */
/*   action/kind/flags 的数字取值与本头常量一致。                      */
/* ------------------------------------------------------------------ */

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* RS_PROTO_H */
