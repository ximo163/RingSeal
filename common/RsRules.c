/*
 * RsRules.c — 便携规则模型与匹配实现。纯 C11，无平台分支；
 * 语义与内核 driver/ 侧等价实现必须一致（tests/ 是活文档）。
 */

#include "RsRules.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* 宽字符忽略大小写比较（ASCII 域折叠，足够匹配进程名/路径/IPv4 串） */
static RS_WCHAR rs_wlower(RS_WCHAR c)
{
    if (c >= 'A' && c <= 'Z') {
        return (RS_WCHAR)(c - 'A' + 'a');
    }
    return c;
}

static size_t rs_wlen(const RS_WCHAR *s)
{
    size_t n = 0;
    while (s[n] != 0) {
        n++;
    }
    return n;
}

/* 整串相等、忽略大小写 */
static int rs_weq(const RS_WCHAR *a, const RS_WCHAR *b)
{
    size_t i = 0;
    for (;;) {
        RS_WCHAR ca = rs_wlower(a[i]);
        RS_WCHAR cb = rs_wlower(b[i]);
        if (ca != cb) {
            return 0;
        }
        if (ca == 0) {
            return 1;
        }
        i++;
    }
}

/* b 是否为 a 的前缀（忽略大小写，逐字符比到 b 结束） */
static int rs_wprefix(const RS_WCHAR *a, const RS_WCHAR *b)
{
    size_t i = 0;
    while (b[i] != 0) {
        if (a[i] == 0) {
            return 0;
        }
        if (rs_wlower(a[i]) != rs_wlower(b[i])) {
            return 0;
        }
        i++;
    }
    return 1;
}

/* 窄串 → 宽串拷贝（ASCII 域；逐字符零扩展），含 NUL 终止；
 * 源超长（含 NUL 超过 cap）返回 0。 */
static int rs_widen(RS_WCHAR *dst, size_t cap, const char *src)
{
    size_t i = 0;
    if (cap == 0) {
        return 0;
    }
    for (;;) {
        unsigned char c = (unsigned char)src[i];
        if (i >= cap - 1 && c != 0) {
            return 0;
        }
        dst[i] = (RS_WCHAR)c;
        if (c == 0) {
            return 1;
        }
        i++;
    }
}

/* 宽串 → 窄串拷贝（ASCII 域），含 NUL 终止；非 ASCII 或超长返回 0。 */
static int rs_narrow(char *dst, size_t cap, const RS_WCHAR *src)
{
    size_t i = 0;
    if (cap == 0) {
        return 0;
    }
    for (;;) {
        RS_WCHAR c = src[i];
        if (c > 0x7f) {
            return 0; /* 持久化面只承诺 ASCII 域无损 */
        }
        if (i >= cap - 1 && c != 0) {
            return 0;
        }
        dst[i] = (char)c;
        if (c == 0) {
            return 1;
        }
        i++;
    }
}

void rs_rules_init(RS_RULE_TABLE *table)
{
    if (table == NULL) {
        return;
    }
    table->count = 0;
}

int rs_rules_add(RS_RULE_TABLE *table, RS_U32 action, RS_U32 kind,
                 const RS_WCHAR *process, const RS_WCHAR *target, RS_U32 flags)
{
    RS_RULE *r;
    size_t plen;
    size_t tlen;

    if (table == NULL || process == NULL || target == NULL) {
        return 0;
    }
    if (table->count >= RS_RULE_MAX) {
        return 0;
    }
    plen = rs_wlen(process);
    tlen = rs_wlen(target);
    if (plen == 0 || plen >= RS_PROCESS_MAX || tlen == 0 || tlen >= RS_TARGET_MAX) {
        return 0;
    }
    if (flags != 0 && flags != RS_RULE_PREFIX && flags != RS_RULE_WILDCARD) {
        return 0;
    }

    r = &table->rules[table->count];
    r->action = action;
    r->kind = kind;
    r->flags = flags;
    memcpy(r->process, process, (plen + 1) * sizeof(RS_WCHAR));
    memcpy(r->target, target, (tlen + 1) * sizeof(RS_WCHAR));
    table->count++;
    return 1;
}

int rs_rules_del(RS_RULE_TABLE *table, RS_U32 index)
{
    RS_U32 tail;

    if (table == NULL || index >= table->count) {
        return 0;
    }
    tail = table->count - index - 1;
    if (tail > 0) {
        memmove(&table->rules[index], &table->rules[index + 1],
                tail * sizeof(RS_RULE));
    }
    table->count--;
    return 1;
}

int rs_rules_match(const RS_RULE_TABLE *table, RS_U32 kind,
                   const RS_WCHAR *process, const RS_WCHAR *target)
{
    RS_U32 i;

    if (table == NULL || process == NULL || target == NULL) {
        return -1;
    }
    for (i = 0; i < table->count; i++) {
        const RS_RULE *r = &table->rules[i];
        int target_hit;

        if (r->kind != kind) {
            continue;
        }
        if (!rs_weq(r->process, process)) {
            continue;
        }
        if ((r->flags & RS_RULE_WILDCARD) != 0 && r->target[0] == '*' && r->target[1] == 0) {
            target_hit = 1;
        } else if ((r->flags & RS_RULE_PREFIX) != 0) {
            target_hit = rs_wprefix(target, r->target);
        } else {
            target_hit = rs_weq(r->target, target);
        }
        if (target_hit) {
            return (int)r->action;
        }
    }
    return -1;
}

static const char *rs_flags_word(RS_U32 flags)
{
    if (flags == RS_RULE_PREFIX) {
        return "prefix";
    }
    if (flags == RS_RULE_WILDCARD) {
        return "wildcard";
    }
    return "";
}

RS_U32 rs_rules_serialize(const RS_RULE_TABLE *table, char *buf, RS_U32 cap)
{
    RS_U32 need = 0;
    RS_U32 written = 0;
    RS_U32 i;
    int overflow = 0;

    if (table == NULL) {
        return 0;
    }
    if (buf != NULL && cap > 0) {
        buf[0] = '\0';
    }
    for (i = 0; i < table->count; i++) {
        const RS_RULE *r = &table->rules[i];
        char proc[RS_PROCESS_MAX];
        char tgt[RS_TARGET_MAX];
        char line[RS_PROCESS_MAX + RS_TARGET_MAX + 64];
        int len;

        if (!rs_narrow(proc, sizeof(proc), r->process) ||
            !rs_narrow(tgt, sizeof(tgt), r->target)) {
            return 0;
        }
        len = snprintf(line, sizeof(line), "%lu\t%lu\t%s\t%s\t%s\n",
                       (unsigned long)r->action, (unsigned long)r->kind,
                       proc, tgt, rs_flags_word(r->flags));
        if (len < 0 || (size_t)len >= sizeof(line)) {
            return 0;
        }
        need += (RS_U32)len;
        if (buf == NULL || cap == 0) {
            continue;
        }
        if (overflow || written + (RS_U32)len >= cap) {
            RS_U32 remain;
            overflow = 1;
            remain = cap - written;
            if (remain > 1) {
                memcpy(buf + written, line, remain - 1);
                buf[cap - 1] = '\0';
                written = cap - 1;
            }
            continue;
        }
        memcpy(buf + written, line, (size_t)len);
        written += (RS_U32)len;
        buf[written] = '\0';
    }

    if (buf == NULL || cap == 0) {
        return need;
    }
    if (overflow) {
        return 0;
    }
    return written;
}

int rs_rules_parse_line(const char *line, RS_RULE *out)
{
    const char *fields[5];
    size_t lens[5];
    const char *p;
    int nf = 0;
    char proc[RS_PROCESS_MAX];
    char tgt[RS_TARGET_MAX];
    char action_s[16];
    char kind_s[16];
    char *end;
    unsigned long action;
    unsigned long kind;
    RS_U32 flags = 0;
    size_t i;

    if (line == NULL || out == NULL) {
        return 0;
    }

    /* 切成恰好 5 段 TAB 分隔字段（第 5 段内不许再有 TAB） */
    p = line;
    fields[0] = p;
    for (i = 0; p[i] != '\0'; i++) {
        if (p[i] == '\t') {
            if (nf >= 4) {
                return 0; /* 多于 5 段 */
            }
            lens[nf] = (size_t)(&p[i] - fields[nf]);
            nf++;
            fields[nf] = &p[i + 1];
        }
    }
    if (nf != 4) {
        return 0; /* 不足 5 段 */
    }
    lens[4] = strlen(fields[4]);

    if (lens[0] == 0 || lens[0] >= sizeof(action_s) ||
        lens[1] == 0 || lens[1] >= sizeof(kind_s) ||
        lens[2] == 0 || lens[2] >= RS_PROCESS_MAX ||
        lens[3] == 0 || lens[3] >= RS_TARGET_MAX) {
        return 0;
    }

    memcpy(action_s, fields[0], lens[0]);
    action_s[lens[0]] = '\0';
    memcpy(kind_s, fields[1], lens[1]);
    kind_s[lens[1]] = '\0';
    memcpy(proc, fields[2], lens[2]);
    proc[lens[2]] = '\0';
    memcpy(tgt, fields[3], lens[3]);
    tgt[lens[3]] = '\0';

    /* 动作与类别：纯数字、无前后空白、在定义域内 */
    action = strtoul(action_s, &end, 10);
    if (end != action_s + lens[0] || action > RS_ACTION_ASK) {
        return 0;
    }
    kind = strtoul(kind_s, &end, 10);
    if (end != kind_s + lens[1] || kind > RS_KIND_NET) {
        return 0;
    }

    /* 标志：空 / prefix / wildcard */
    if (lens[4] == 0) {
        flags = 0;
    } else if (lens[4] == 6 && memcmp(fields[4], "prefix", 6) == 0) {
        flags = RS_RULE_PREFIX;
    } else if (lens[4] == 8 && memcmp(fields[4], "wildcard", 8) == 0) {
        flags = RS_RULE_WILDCARD;
    } else {
        return 0;
    }

    if (!rs_widen(out->process, RS_PROCESS_MAX, proc) ||
        !rs_widen(out->target, RS_TARGET_MAX, tgt)) {
        return 0;
    }
    out->action = (RS_U32)action;
    out->kind = (RS_U32)kind;
    out->flags = flags;
    return 1;
}

int rs_rules_parse(RS_RULE_TABLE *table, const char *text)
{
    const char *p;
    RS_RULE rule;

    if (table == NULL || text == NULL) {
        return 0;
    }
    p = text;
    while (*p != '\0') {
        const char *nl = strchr(p, '\n');
        size_t len = nl != NULL ? (size_t)(nl - p) : strlen(p);
        char line[RS_PROCESS_MAX + RS_TARGET_MAX + 64];

        if (len >= sizeof(line)) {
            return 0;
        }
        memcpy(line, p, len);
        line[len] = '\0';
        if (len > 0 && line[len - 1] == '\r') {
            line[len - 1] = '\0';
        }
        if (line[0] != '\0') {
            if (!rs_rules_parse_line(line, &rule)) {
                return 0;
            }
            if (!rs_rules_add(table, rule.action, rule.kind,
                              rule.process, rule.target, rule.flags)) {
                return 0;
            }
        }
        if (nl == NULL) {
            break;
        }
        p = nl + 1;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* 网络目标词形判别（头注成文面；纯函数零平台依赖）                        */
/* ------------------------------------------------------------------ */

/* 十进制端口段（1–5 位，值 ≤65535）：成词返回 1 并写 *portOut；病态 0。 */
static int rs_parse_port(const char *s, size_t len, RS_U32 *portOut)
{
    RS_U32 v = 0;
    size_t i;

    if (len == 0 || len > 5) {
        return 0;
    }
    for (i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return 0;
        }
        v = v * 10u + (RS_U32)(s[i] - '0');
    }
    if (v > 65535u) {
        return 0;
    }
    if (portOut != NULL) {
        *portOut = v;
    }
    return 1;
}

/* IPv4 段（1–3 位十进制，值 ≤255；前导零按字面接受——词面宽容方向：
 * "010.0.0.1" 成词并按十进制 10 消费，与 inet_pton 传统语义一致） */
static int rs_ipv4_octet(const char *s, size_t len)
{
    RS_U32 v = 0;
    size_t i;

    if (len == 0 || len > 3) {
        return 0;
    }
    for (i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return 0;
        }
        v = v * 10u + (RS_U32)(s[i] - '0');
    }
    return v <= 255u;
}

/* 主机段（s[0,len)）是否合法 IPv4 字面量：四段点分十进制。 */
static int rs_is_ipv4_host(const char *s, size_t len)
{
    size_t segStart = 0;
    size_t i;
    int    segs = 0;

    for (i = 0; i <= len; i++) {
        if (i == len || s[i] == '.') {
            if (!rs_ipv4_octet(s + segStart, i - segStart)) {
                return 0;
            }
            segs++;
            segStart = i + 1;
        }
    }
    return segs == 4;
}

/* 主机段是否合法 IPv6 字面量：字符域 [0-9A-Fa-f:.]，至多一个 "::"，
 * 单冒号分隔段每段 1–4 位十六进制；尾段可为点分四段混写（按 IPv4
 * 段规则校验该尾段），'::' 两侧零长合法。本判别是词面粗验（目标是
 * 区分「IP 字面量」与「域名」两族）——服务端真解析仍交 GetAddrInfoW
 * 做权威判定，粗验的病态漏网之鱼在那层被收。 */
static int rs_is_ipv6_host(const char *s, size_t len)
{
    int    hasColon = 0;
    int    dblColon = 0;
    size_t i;

    if (len == 0 || len > 45) { /* IPv6 字面量上界 45（混写形） */
        return 0;
    }
    for (i = 0; i < len; i++) {
        char c = s[i];

        if (c == ':') {
            hasColon = 1;
            if (i + 1 < len && s[i + 1] == ':') {
                if (dblColon) {
                    return 0; /* 至多一个 "::" */
                }
                dblColon = 1;
                i++; /* 跳过双冒号第二位 */
            }
        } else if (c == '.') {
            /* 点分只允许出现在混写尾段——粗验不定位，字符域合法即过，
             * 权威校验在 GetAddrInfoW */
        } else if (!((c >= '0' && c <= '9') ||
                     (c >= 'a' && c <= 'f') ||
                     (c >= 'A' && c <= 'F'))) {
            return 0;
        }
    }
    return hasColon;
}

/* 主机段是否合法域名形（头注词面）：字符域 [A-Za-z0-9.-]，标签
 * 1–63 字符、不以 '-' 起止、至少含一个字母；尾点病态（v1 不引
 * FQDN 根写法）。 */
static int rs_is_domain_host(const char *s, size_t len)
{
    size_t labelLen = 0;
    int    hasAlpha = 0;
    size_t i;

    if (len == 0 || len > 253) { /* DNS 域名上界 253 字符 */
        return 0;
    }
    for (i = 0; i < len; i++) {
        char c = s[i];

        if (c == '.') {
            if (labelLen == 0) {
                return 0; /* 空标签：首点/连点/尾点皆病态 */
            }
            if (s[i - 1] == '-') {
                return 0; /* 标签以 '-' 止 */
            }
            labelLen = 0;
            continue;
        }
        if (!((c >= '0' && c <= '9') ||
              (c >= 'a' && c <= 'z') ||
              (c >= 'A' && c <= 'Z') ||
              c == '-')) {
            return 0;
        }
        if (labelLen == 0 && c == '-') {
            return 0; /* 标签以 '-' 起 */
        }
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
            hasAlpha = 1;
        }
        labelLen++;
        if (labelLen > 63) {
            return 0;
        }
    }
    if (labelLen == 0 || s[len - 1] == '-') {
        return 0; /* 尾点（空尾标签）或尾 '-' */
    }
    return hasAlpha;
}

int rs_nettarget_classify(const char *s, RS_NETTARGET *out)
{
    size_t len;
    size_t hostLen;
    RS_U32 port = 0;
    int    hasPort = 0;
    RS_U32 kind;
    size_t colonPos = 0;
    size_t colonCount = 0;
    int    hasDot = 0;
    size_t i;

    if (s == NULL) {
        return 0;
    }
    len = strlen(s);
    if (len == 0 || len >= RS_TARGET_MAX) {
        return 0;
    }

    for (i = 0; i < len; i++) {
        if (s[i] == ':') {
            colonCount++;
            colonPos = i;
        } else if (s[i] == '.') {
            hasDot = 1;
        }
    }

    /* 端口截取只发生在两族领地分明的场景（':port' 是 IPv4/域名语法
     * 位，两族词面都不含冒号——多冒号词里的 ':数字' 尾天然疑是 IPv6
     * 段，除混写形外一律按裸 IPv6 消费）：
     *   1. 单冒号词（IPv4/域名带口领地）恒试截；
     *   2. 多冒号词只在混写形（含 '.'——点分段锚定了「具体主机地址」
     *      语义，'::ffff:1.2.3.4:443' 的 ':443' 只能是口）试截。
     * 截取成立要求：末位冒号非 '::' 成员、端口段 1–5 位纯数字、
     * 剥口主机段本身成词（IPv4/域名/IPv6 任一）。 */
    hostLen = len;
    if (colonCount == 1 ||
        (colonCount > 1 && hasDot && colonPos > 0 && s[colonPos - 1] != ':')) {
        size_t portLen = len - colonPos - 1;
        RS_U32 pv = 0;
        int    digitsOnly = portLen > 0;
        size_t k;

        for (k = 0; k < portLen && digitsOnly; k++) {
            if (s[colonPos + 1 + k] < '0' || s[colonPos + 1 + k] > '9') {
                digitsOnly = 0;
            }
        }
        if (digitsOnly && rs_parse_port(s + colonPos + 1, portLen, &pv) &&
            (rs_is_ipv4_host(s, colonPos) ||
             rs_is_domain_host(s, colonPos) ||
             rs_is_ipv6_host(s, colonPos))) {
            hasPort = 1;
            port = pv;
            hostLen = colonPos;
        }
    }

    /* 主机段判别三形（IPv4 先行——全数字+点的词归 IP 族不归域名）。
     * 无冒号词只剩 IPv4/域名两族（域名族词面不含冒号——病态口尾
     * 已在上面的截取里被剥或判病，落此的无冒号词按两族直判）。 */
    if (colonCount == 0) {
        if (rs_is_ipv4_host(s, len)) {
            kind = RS_NETTARGET_IPV4;
        } else if (rs_is_domain_host(s, len)) {
            kind = RS_NETTARGET_DOMAIN;
        } else {
            return 0;
        }
        hostLen = len;
    } else if (hasPort && rs_is_ipv4_host(s, hostLen)) {
        /* 截取成功的 IPv4 带口形（IPv4 族词面不含冒号，带冒号的
         * IPv4 词只可能是截取产物——截取未成立的含冒号词绝无合法
         * IPv4 解释，直接落畸形面） */
        kind = RS_NETTARGET_IPV4;
    } else if (rs_is_ipv6_host(s, hostLen) &&
               (hasPort || colonCount > 1 || !hasDot)) {
        /* IPv6 合法解释限于：截取成功的带口混写、多冒号裸地址、
         * 或无点的单冒号病词——单冒号+含点而未截取的病词
         * （'1.2.3.4:'/'1.2.3.4:65536'/'1.2.3.4:abc'）按 IPv4 领地
         * 畸形收敛，不许被 IPv6 字符域宽贷收编（见下畸形注） */
        kind = RS_NETTARGET_IPV6;
    } else if (hasPort && rs_is_domain_host(s, hostLen)) {
        kind = RS_NETTARGET_DOMAIN;
    } else {
        /* 剩余含冒号词全是病态面：'1.2.3.4:'（空口）、'1.2.3.4:abc'
         * （非数字口尾成 IPv6 字符域漏网）、'1.2.3.4:65536'（口超域）、
         * 'example.com:443x' 等——畸形方向收敛，绝不按截断/宽贷放行
         * （放行则病态口被静默丢弃，用户以为控了口其实没控） */
        return 0;
    }

    if (out != NULL) {
        out->kind = kind;
        out->hostLen = (RS_U32)hostLen;
        out->port = port;
        out->hasPort = (RS_U32)hasPort;
    }
    return 1;
}


int rs_nettarget_classify_w(const RS_WCHAR *s, RS_NETTARGET *out)
{
    char   narrow[RS_TARGET_MAX];
    size_t i;

    if (s == NULL) {
        return 0;
    }
    for (i = 0; i < RS_TARGET_MAX; i++) {
        RS_WCHAR c = s[i];

        if (c == 0) {
            narrow[i] = '\0';
            return rs_nettarget_classify(narrow, out);
        }
        if (c > 0x7f) {
            return 0; /* 词面字符全在 ASCII 域 */
        }
        narrow[i] = (char)c;
    }
    return 0; /* 超 RS_TARGET_MAX 无 NUL：畸形 */
}
