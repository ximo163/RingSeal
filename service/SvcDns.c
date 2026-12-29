/*
 * SvcDns.c — 域名目标的服务侧解析展开（issue #39 落地）。
 *
 * 背景契约（成文于 common/RsProto.h RS_KERNEL_ASK 注释）：内核联网匹配面
 * 只认字面 ip:port（IP-only 契约）——用户在界面/弹框递进来的域名形目标
 * （"example.com:443"）原样入表则与任何内核目标串永不相等，静默永不命中。
 * 本模块是域名粒度落地的服务侧半边：net 规则目标为域名形时，GetAddrInfoW
 * 解析域名、把每个 A/AAAA 结果落成等价 ip:port 规则（多地址全展开，口照
 * 原词）；内核契约不动。
 *
 * 解析时效取舍（issue 明令成文登记，v1 取简单形）：
 *   **一次性快照**——解析发生在规则入库当下，展开出的 ip:port 规则是
 *   那一时刻的 DNS 答案；域名后续改指（DNS 记录变更/故障转移/CDN 漂移）
 *   不追随。用户要刷新答案只能删了重加。v1 取此形：无后台重解析线程、
 *   无 TTL 跟踪——取舍的代价（答案陈旧）按「管控规则的时效由用户管理」
 *   成文，周期重解析留待后续立项。
 *
 * 端口语义（与内核匹配契约对位）：
 *   - 带口域名（"example.com:443"）：展开为多条 "ip:443"；
 *   - 无口域名（"example.com"）：展开为多条纯 "ip"——契约口径「纯 IP
 *     无端口 = 该 IP 任意端口」（内核 NetOps.c RsNetMatchTarget 的裸
 *     IP 二次匹配消费此形）；
 *   - 口 0 特例（"example.com:0"）：口 0 不是真实端口语义，按无口同
 *     形展开为纯 "ip"（任意端口）——内核侧 ":0" 尾同样触发裸 IP 二次
 *     匹配，两态语义对位。
 *
 * 词形判别走 common/RsRules.h 的 rs_nettarget_classify（唯一权威）；
 * 域名/IP 格式化（v4 点分十进制、v6 RFC5952 压缩形）与内核 NetOps.c
 * 同款手工铺排——两侧同形才能保证「服务落的规则串」与「内核拼的目标
 * 串」逐字相等。IPv6 压缩形在内核是 "::1" 形，服务展开也必须产出
 * "::1"——同形铁律，故本文件的格式化逻辑是 NetOps.c 的用户态镜像
 * （字节序语义按 Winsock 面调整：GetAddrInfoW 的 v4 地址是网络序、
 * v6 16 字节网络序，与内核引擎递主机序 UINT32 的面不同，转换处成文）。
 *
 * 用户态组件只用 Win32 API；GetAddrInfoW 是文档面（ws2tcpip.h/ws2_32）。
 */

/* winsock2.h 必须先于 windows.h（RsSvc.h 含后者）——Winsock1 与
 * Winsock2 定义撞车是 SDK 成文约束，include 序在此强制。 */
#include <winsock2.h>
#include <ws2tcpip.h>

#include <stdio.h>
#include <string.h>
#include <wchar.h> /* wcscpy_s 的文档头是 wchar.h——显式包含 */

#include "RsSvc.h"

/* Winsock 一次性初始化：WSAStartup 幂等（重复调用只递增内部计数），
 * 服务进程内唯一用户即本模块——按需首调初始化，进程生命期内不对应
 * WSACleanup（服务收口时进程整体退场，配对清理无增益；成文登记）。 */
static int
SvcDnsEnsureWsa(void)
{
    static volatile LONG wsaState = 0; /* 0=未试 1=已就绪 -1=失败 */
    WSADATA wsd;
    int     rc;

    if (InterlockedCompareExchange(&wsaState, 0, 1) == 1) {
        return 1;
    }
    if (wsaState == -1) {
        return 0;
    }
    rc = WSAStartup(MAKEWORD(2, 2), &wsd);
    if (rc != 0) {
        InterlockedExchange(&wsaState, -1);
        return 0;
    }
    InterlockedExchange(&wsaState, 1);
    return 1;
}

/* IPv4 点分十进制：网络序 UINT32 → "a.b.c.d"（与内核 RsNetFormatIpv4
 * 同输出形；字节序语义按 Winsock 面——SOCKADDR_IN 的 sin_addr 是网络序，
 * 高位字节即网络序第一字节，与内核主机序入参差一层转换，此处成文）。 */
static size_t
SvcDnsFormatIpv4(unsigned long addrNetworkOrder, char *buf, size_t cap)
{
    unsigned long host = ntohl(addrNetworkOrder);
    size_t n = 0;
    int    shift;

    for (shift = 24;; shift -= 8) {
        unsigned long octet = (host >> shift) & 0xFFu;
        char digits[3];
        int  dn = 0;
        int  j;

        if (octet >= 100) {
            digits[dn++] = (char)('0' + octet / 100);
            digits[dn++] = (char)('0' + (octet / 10) % 10);
            digits[dn++] = (char)('0' + octet % 10);
        } else if (octet >= 10) {
            digits[dn++] = (char)('0' + octet / 10);
            digits[dn++] = (char)('0' + octet % 10);
        } else {
            digits[dn++] = (char)('0' + octet);
        }
        for (j = 0; j < dn; j++) {
            if (n + 1 >= cap) {
                return 0;
            }
            buf[n++] = digits[j];
        }
        if (shift == 0) {
            break;
        }
        if (n + 1 >= cap) {
            return 0;
        }
        buf[n++] = '.';
    }
    if (n >= cap) {
        return 0;
    }
    buf[n] = '\0';
    return n;
}

/* IPv6 RFC 5952 压缩形：16 字节网络序 → "xxxx::xxxx"——与内核
 * RsNetFormatIpv6 逐字同逻辑同输出（同形铁律，见文件头注）。 */
static size_t
SvcDnsFormatIpv6(const unsigned char *addrBytes, char *buf, size_t cap)
{
    unsigned short w[8];
    size_t i;
    int    bestStart = -1;
    size_t bestLen = 0;
    int    curStart = -1;
    size_t curLen = 0;
    size_t n = 0;
    static const char hex[] = "0123456789abcdef";

    for (i = 0; i < 8; i++) {
        w[i] = (unsigned short)((addrBytes[i * 2] << 8) | addrBytes[i * 2 + 1]);
    }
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
        bestStart = -1;
        bestLen = 0;
    }

    for (i = 0; i < 8; i++) {
        size_t digit;
        int    started;

        if (bestStart >= 0 && (int)i == bestStart) {
            if (n + 2 >= cap) {
                return 0;
            }
            buf[n++] = ':';
            buf[n++] = ':';
            i += bestLen - 1;
            if (i == 7) {
                break;
            }
            continue;
        }
        if (n != 0 && buf[n - 1] != ':') {
            if (n + 1 >= cap) {
                return 0;
            }
            buf[n++] = ':';
        }
        started = 0;
        for (digit = 0; digit < 4; digit++) {
            char c = hex[(w[i] >> (12 - digit * 4)) & 0xF];

            if (c != '0' || started || digit == 3) {
                if (n + 1 >= cap) {
                    return 0;
                }
                buf[n++] = c;
                started = 1;
            }
        }
    }
    if (n == 0) {
        if (n + 2 >= cap) {
            return 0;
        }
        buf[n++] = ':';
        buf[n++] = ':';
    }
    if (n >= cap) {
        return 0;
    }
    buf[n] = '\0';
    return n;
}

/* 十进制端口串（0–65535 至多 5 位） */
static size_t
SvcDnsFormatPort(unsigned int port, char *buf, size_t cap)
{
    char digits[5];
    size_t n = 0;
    size_t i;
    size_t out = 0;
    unsigned int v = port;

    if (v == 0) {
        digits[n++] = '0';
    } else {
        while (v != 0 && n < sizeof(digits)) {
            digits[n++] = (char)('0' + (v % 10));
            v /= 10;
        }
    }
    for (i = 0; i < n; i++) {
        if (out + 1 >= cap) {
            return 0;
        }
        buf[out++] = digits[n - 1 - i];
    }
    if (out >= cap) {
        return 0;
    }
    buf[out] = '\0';
    return out;
}

/* ------------------------------------------------------------------ */
/* 单个地址 → ip[:port] 目标串（宽串）。bare=1 时无端口段（纯 IP 任意    */
/* 端口契约形）。失败返回 0。                                            */
/* ------------------------------------------------------------------ */
static int
SvcDnsFormatTargetW(const void *addr, int family, int bare,
                    unsigned int port, WCHAR *out, size_t capChars)
{
    char ipBuf[48];
    char portBuf[8];
    char target[64];
    size_t n = 0;
    size_t i;

    if (family == AF_INET) {
        const SOCKADDR_IN *sin = (const SOCKADDR_IN *)addr;

        if (SvcDnsFormatIpv4(sin->sin_addr.S_un.S_addr, ipBuf, sizeof(ipBuf)) == 0) {
            return 0;
        }
    } else if (family == AF_INET6) {
        const SOCKADDR_IN6 *sin6 = (const SOCKADDR_IN6 *)addr;

        if (SvcDnsFormatIpv6(sin6->sin6_addr.u.Byte, ipBuf, sizeof(ipBuf)) == 0) {
            return 0;
        }
    } else {
        return 0;
    }

    /* 拼 "ip[:port]"（窄串 ASCII 域，随后零扩展成宽串） */
    for (i = 0; ipBuf[i] != '\0'; i++) {
        if (n + 1 >= sizeof(target)) {
            return 0;
        }
        target[n++] = ipBuf[i];
    }
    if (!bare) {
        if (SvcDnsFormatPort(port, portBuf, sizeof(portBuf)) == 0) {
            return 0;
        }
        if (n + 1 >= sizeof(target)) {
            return 0;
        }
        target[n++] = ':';
        for (i = 0; portBuf[i] != '\0'; i++) {
            if (n + 1 >= sizeof(target)) {
                return 0;
            }
            target[n++] = portBuf[i];
        }
    }
    target[n] = '\0';

    /* ASCII 零扩展成宽串（契约层头注面：纯 ASCII 无损） */
    if (n + 1 > capChars) {
        return 0;
    }
    for (i = 0; i <= n; i++) {
        out[i] = (WCHAR)(unsigned char)target[i];
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* 解析展开主面（SvcRulesNetAddTarget 的域名支调用）：                    */
/*   hostWide 主机段（已剥口的纯域名）+ port/hasPort → GetAddrInfoW       */
/*   → 逐 A/AAAA 结果回调 cb(targetWide, ctx)。解析失败/零结果返回 0；    */
/*   回调拒收（返回 0）即中断上抛失败。                                  */
/* ------------------------------------------------------------------ */
int
SvcDnsResolveExpand(const WCHAR *hostWide, unsigned int port, int hasPort,
                    SvcDnsTargetCb cb, void *ctx)
{
    ADDRINFOW hints;
    ADDRINFOW *result = NULL;
    ADDRINFOW *it;
    WCHAR     serviceBuf[8];
    const WCHAR *service = NULL;
    int       rc;
    int       emitted = 0;
    int       bare;

    if (hostWide == NULL || cb == NULL) {
        return 0;
    }
    if (!SvcDnsEnsureWsa()) {
        return 0;
    }

    /* 口 0 特例与无口同形：纯 IP 任意端口契约（文件头注成文） */
    bare = !hasPort || port == 0;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;   /* A/AAAA 全收——多地址全展开 */
    hints.ai_socktype = SOCK_STREAM; /* 联网管控面是连接流（TCP），
                                      * 限型去重——不限型同一地址按
                                      * SOCK_STREAM/DGRAM/RAW 各出一
                                      * 条，展开规则三倍冗余 */
    if (!bare) {
        /* 端口段随身进解析（service 参数），地址结果不带口语义——
         * 口在展开串拼装时照原词回填（解析只为拿地址族集合） */
        swprintf_s(serviceBuf, sizeof(serviceBuf) / sizeof(serviceBuf[0]),
                   L"%u", port);
        service = serviceBuf;
    }

    rc = GetAddrInfoW(hostWide, service, &hints, &result);
    if (rc != 0 || result == NULL) {
        return 0; /* 解析失败：调用方按「不落静默空规则」上行 ERR */
    }

    for (it = result; it != NULL; it = it->ai_next) {
        WCHAR targetWide[RS_TARGET_MAX];

        if (it->ai_family != AF_INET && it->ai_family != AF_INET6) {
            continue;
        }
        if (!SvcDnsFormatTargetW(it->ai_addr, it->ai_family, bare, port,
                                 targetWide, RS_TARGET_MAX)) {
            continue;
        }
        if (!cb(targetWide, ctx)) {
            FreeAddrInfoW(result);
            return 0; /* 落规则拒收（表满等）——中断上抛，不静默半展 */
        }
        emitted++;
    }

    FreeAddrInfoW(result);
    /* 零地址结果（域名存在但无 A/AAAA 记录——病态面）按失败上行 */
    return emitted > 0 ? 1 : 0;
}
