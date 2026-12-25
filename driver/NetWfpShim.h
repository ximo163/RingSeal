/*
 * NetWfpShim.h — WFP TU 专属的世界桥接（只许被 NetOps.c 包含，且只能在
 * <ntddk.h> 之后、<fwpsk.h> 之前）。
 *
 * 为什么存在（三轮 CI 同因早停后的定案，机制已按 WDK 头原文实证）：
 *
 *   fwpsk.h 自身会 #include ndis.h/ws2def.h/ws2ipdef.h/netioapi.h——
 *   「必须先手工包含 ndis.h」的说法对 fwpsk.h 不成立（它自己就引）。
 *   真正的一堵墙是：ws2def 系类型世界与 fltKernel.h 的 ntifs 世界在
 *   同一翻译单元内不可调和（本仓 issue #4 旧注已实证 ws2ipdef/in6addr
 *   与 ntifs 系同名定义撞车；微软全部 WFP callout 样例——inspect/
 *   msnmntr/WFPSampler——一律以 ntddk.h(+wdf.h) 开局、从不与
 *   fltKernel.h 同单元，旁证两个世界官方即分灶）。两轮 CI 的
 *   C2371/C2370/C2040 雪崩（fwpsk.h 2739/3094 起）全是这堵墙的级联，
 *   与 ndis.h 缺不缺无关。
 *
 *   因此本驱动把 WFP 面切进独立 TU（NetOps.c）：该单元**不引**
 *   fltKernel.h/RingSeal.h，以 ntddk.h 纯世界开局——微软样例的实证
 *   可编译形态。但 fwpsk.h 自引的 ws2def.h/ws2ipdef.h/netioapi.h 在
 *   纯内核 TU 里仍不能全量展开（ifdef/nldef/iphlp 系声明面在 km 与
 *   um 之间另有依赖，样例靠 wdf.h 世界垫平——本驱动是 WDM/minifilter
 *   混合，不引 KMDF），故采用**预定义 shim**：把 fwpsk.h 编译所必需
 *   的 ws2def/ifdef/inaddr/in6addr 类型按 WDK 原文逐字预置，再预置
 *   各头的 include guard——fwpsk.h 自引这几个头时全部空转，类型却
 *   已齐备。shim 的每条定义都是从 WDK 头原文逐字抄录（版本 10.0.x
 *   三版 10240/14393/16299 逐字一致，26100 同族），字节布局即 ABI，
 *   不存在「差不多就行」。
 *
 *   铁律：本头只净出类型定义，零函数声明零 extern 变量；消费面只有
 *   NetOps.c 一处。任何其它 TU 包含本头都是错误——file 面世界
 *   （fltKernel.h）与 net 面世界（ntddk.h+本头+fwpsk.h）分灶是
 *   结构决定，不是口味。
 */

#ifndef RS_NETWFP_SHIM_H
#define RS_NETWFP_SHIM_H

/* ---- ws2def.h 系（WDK shared/ws2def.h 原文逐字，取值条件分支按        */
/*      内核恒真分支 _WIN32_WINNT >= 0x0600 落定——驱动 TargetVersion     */
/*      Windows10，0x0A00 >> 0x0600，分支选择无自由度） ----              */

typedef USHORT ADDRESS_FAMILY;

#ifndef s_addr
#define s_addr  S_un.S_addr /* can be used for most tcp & ip code */
#define s_host  S_un.S_un_b.s_b2    // host on imp
#define s_net   S_un.S_un_b.s_b1    // network
#define s_imp   S_un.S_un_w.s_w2    // imp
#define s_impno S_un.S_un_b.s_b4    // imp #
#define s_lh    S_un.S_un_b.s_b3    // logical host

typedef struct in_addr {
        union {
                struct { UCHAR s_b1,s_b2,s_b3,s_b4; } S_un_b;
                struct { USHORT s_w1,s_w2; } S_un_w;
                ULONG S_addr;
        } S_un;
} IN_ADDR, *PIN_ADDR, FAR *LPIN_ADDR;
#endif /* s_addr */

#ifndef s6_addr
typedef struct in6_addr {
    union {
        UCHAR       Byte[16];
        USHORT      Word[8];
    } u;
} IN6_ADDR, *PIN6_ADDR, FAR *LPIN6_ADDR;

#define in_addr6 in6_addr
#define _S6_un      u
#define _S6_u8      Byte
#define s6_addr     _S6_un._S6_u8
#define s6_bytes    u.Byte
#define s6_words    u.Word
#endif /* s6_addr */

typedef struct sockaddr {
    ADDRESS_FAMILY sa_family;           // Address family.
    CHAR sa_data[14];                   // Up to 14 bytes of direct address.
} SOCKADDR, *PSOCKADDR, FAR *LPSOCKADDR;

/* sockaddr_storage 填充宏（原文；sizeof 在类型定义点求值，与编译期
 * 常量无异——数组维度合法） */
#define _SS_MAXSIZE 128                 // Maximum size
#define _SS_ALIGNSIZE (sizeof(__int64)) // Desired alignment
#define _SS_PAD1SIZE (_SS_ALIGNSIZE - sizeof(USHORT))
#define _SS_PAD2SIZE (_SS_MAXSIZE - (sizeof(USHORT) + _SS_PAD1SIZE + _SS_ALIGNSIZE))

typedef struct sockaddr_storage {
    ADDRESS_FAMILY ss_family;      // address family
    CHAR __ss_pad1[_SS_PAD1SIZE];  // 6 byte pad
    __int64 __ss_align;            // Field to force desired structure alignment
    CHAR __ss_pad2[_SS_PAD2SIZE];  // 112 byte pad to achieve desired size
} SOCKADDR_STORAGE_LH, *PSOCKADDR_STORAGE_LH, FAR *LPSOCKADDR_STORAGE_LH;

typedef SOCKADDR_STORAGE_LH SOCKADDR_STORAGE;
typedef SOCKADDR_STORAGE *PSOCKADDR_STORAGE, FAR *LPSOCKADDR_STORAGE;

typedef enum {
    IPPROTO_HOPOPTS       = 0,  // IPv6 Hop-by-Hop options
    IPPROTO_ICMP          = 1,
    IPPROTO_IGMP          = 2,
    IPPROTO_GGP           = 3,
    IPPROTO_IPV4          = 4,
    IPPROTO_ST            = 5,
    IPPROTO_TCP           = 6,
    IPPROTO_CBT           = 7,
    IPPROTO_EGP           = 8,
    IPPROTO_IGP           = 9,
    IPPROTO_PUP           = 12,
    IPPROTO_UDP           = 17,
    IPPROTO_IDP           = 22,
    IPPROTO_RDP           = 27,
    IPPROTO_IPV6          = 41, // IPv6 header
    IPPROTO_ROUTING       = 43, // IPv6 Routing header
    IPPROTO_FRAGMENT      = 44, // IPv6 fragmentation header
    IPPROTO_ESP           = 50, // encapsulating security payload
    IPPROTO_AH            = 51, // authentication header
    IPPROTO_ICMPV6        = 58, // ICMPv6
    IPPROTO_NONE          = 59, // IPv6 no next header
    IPPROTO_DSTOPTS       = 60, // IPv6 Destination options
    IPPROTO_ND            = 77,
    IPPROTO_ICLFXBM       = 78,
    IPPROTO_PIM           = 103,
    IPPROTO_PGM           = 113,
    IPPROTO_L2TP          = 115,
    IPPROTO_SCTP          = 132,
    IPPROTO_RAW           = 255,
    IPPROTO_MAX           = 256,
    IPPROTO_RESERVED_RAW  = 257,
    IPPROTO_RESERVED_IPSEC  = 258,
    IPPROTO_RESERVED_IPSECOFFLOAD  = 259,
    IPPROTO_RESERVED_WNV = 260,
    IPPROTO_RESERVED_MAX  = 261
} IPPROTO, *PIPROTO;

typedef enum {
    ScopeLevelInterface    = 1,
    ScopeLevelLink         = 2,
    ScopeLevelSubnet       = 3,
    ScopeLevelAdmin        = 4,
    ScopeLevelSite         = 5,
    ScopeLevelOrganization = 8,
    ScopeLevelGlobal       = 14,
    ScopeLevelCount        = 16
} SCOPE_LEVEL;

typedef struct {
    union {
        struct {
            ULONG Zone : 28;
            ULONG Level : 4;
        };
        ULONG Value;
    };
} SCOPE_ID, *PSCOPE_ID;

typedef struct _WSABUF {
    ULONG len;     /* the length of the buffer */
    CHAR FAR *buf; /* the pointer to the buffer */
} WSABUF, FAR * LPWSABUF;

typedef struct _WSAMSG {
    LPSOCKADDR       name;              /* Remote address */
    INT              namelen;           /* Remote address length */
    LPWSABUF         lpBuffers;         /* Data buffer array */
    ULONG            dwBufferCount;     /* Number of elements in the array */
    WSABUF           Control;           /* Control buffer */
    ULONG            dwFlags;           /* Flags */
} WSAMSG, *PWSAMSG, * FAR LPWSAMSG;

typedef struct _WSACMSGHDR {
    SIZE_T      cmsg_len;
    INT         cmsg_level;
    INT         cmsg_type;
    /* followed by UCHAR cmsg_data[] */
} WSACMSGHDR, *PWSACMSGHDR, FAR *LPWSACMSGHDR;

typedef WSACMSGHDR CMSGHDR, *PCMSGHDR;

/* ---- ifdef.h 系（WDK shared/ifdef.h 原文逐字） ---- */

typedef ULONG NET_IFINDEX, *PNET_IFINDEX;       // Interface Index (ifIndex)
typedef UINT16 NET_IFTYPE, *PNET_IFTYPE;        // Interface Type (IANA ifType)
typedef NET_IFINDEX IF_INDEX, *PIF_INDEX;

/* ---- include guard 预置：fwpsk.h 自引这六个头时全部空转。              */
/*      guard 名按各头原文（ws2def/ws2ipdef/netioapi 是 _Xxx_ 形；        */
/*      inaddr/in6addr 出奇制——guard 即 s_addr/s6_addr 宏本身，           */
/*      上方类型定义块里已带）。ndis.h 不预置——NET_BUFFER_LIST 族是       */
/*      fwpsk.h 注入/引用面的一线类型，必须由真 ndis.h 展开供给；         */
/*      ndis.h 与 ntddk.h 纯世界同居是微软每个 networking 驱动的          */
/*      日常形态，无冲突面。 ---- */

#define _WS2DEF_
#define _WS2IPDEF_
#define _NETIOAPI_H_
/* inaddr/in6addr 的 guard 是 s_addr/s6_addr 宏——上方已定义，天然预置 */
/* ifdef/nldef 由 netioapi 自引，netioapi 已空转故不会触及；            */
/* 但 fwpsk.h 另有路径直引 ifdef.h 的版本存在，保险预置：               */
#define _IFDEF_
#define _NLDEF_

#endif /* RS_NETWFP_SHIM_H */
