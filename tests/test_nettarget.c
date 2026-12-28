/*
 * test_nettarget.c — 网络目标词形判别的语义锁（issue #39：域名/ip:port/
 * 带口域名/畸形词表驱动）。rs_nettarget_classify 是「目标词是什么形」
 * 的唯一权威——服务侧域名解析展开与主界面提示文案都照它分流。
 *
 * 表驱动：每条断言一行词面 + 期望（成词/畸形、形、主机段长、端口、带口位），
 * 逐条独立计数，结尾非零即失败。
 */

#include "RsRules.h"

#include <stdio.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            failures++;                                                 \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
        }                                                               \
    } while (0)

typedef struct CASE_ROW {
    const char *word;
    int         valid;   /* 0=畸形 */
    RS_U32      kind;    /* valid 时有效 */
    RS_U32      hostLen;
    RS_U32      port;
    RS_U32      hasPort;
} CASE_ROW;

static const CASE_ROW gCases[] = {
    /* ---- IPv4 族 ---- */
    { "1.2.3.4",        1, RS_NETTARGET_IPV4,   7, 0,    0 },
    { "1.2.3.4:443",    1, RS_NETTARGET_IPV4,   7, 443,  1 },
    { "1.2.3.4:0",      1, RS_NETTARGET_IPV4,   7, 0,    1 }, /* 口 0 成词——
                          * 契约口径「纯 IP 无端口 = 任意端口」由服务侧剥口
                          * 翻译；词形面只管「带了一个值为 0 的口」这个事实 */
    { "255.255.255.255:65535", 1, RS_NETTARGET_IPV4, 15, 65535, 1 },
    { "0.0.0.0",        1, RS_NETTARGET_IPV4,   7, 0,    0 },
    { "1.2.3.444",      0, 0, 0, 0, 0 },                     /* 段超 255 */
    { "1.2.3.4:65536",  0, 0, 0, 0, 0 },                     /* 口超 65535 */
    { "1.2.3.4:123456", 0, 0, 0, 0, 0 },                     /* 口超 5 位 */
    { "1.2.3",          0, 0, 0, 0, 0 },                     /* 三段非 IPv4
                          * 也非域名（全数字+点无字母）——畸形收敛 */
    { "1.2.3.4.5",      0, 0, 0, 0, 0 },                     /* 五段同理 */
    { "1.2.3.4:",       0, 0, 0, 0, 0 },                     /* 空口尾 */
    { "1.2.3.4:abc",    0, 0, 0, 0, 0 },                     /* 非数字口——
                          * 剥口后主机段带 ':abc' 不成词，裸串含 ':' 但字符
                          * 域非 IPv6（数字+点+冒号缺 hex 段域）→ 畸形 */

    /* ---- IPv6 族 ---- */
    { "::1",            1, RS_NETTARGET_IPV6,   3, 0,    0 },
    { "::1:443",        1, RS_NETTARGET_IPV6,   7, 0,    0 }, /* 裸 IPv6
                          * 地址消费（词面裁决：能按裸 IP 消费的按 IP——
                          * 写 '::1:443' 的人指的是地址），不带口 */
    { "fe80::1",        1, RS_NETTARGET_IPV6,   7, 0,    0 },
    { "fe80::1:80",     1, RS_NETTARGET_IPV6,   10, 0,   0 }, /* 同上：裸地址 */
    { "2001:db8::1",    1, RS_NETTARGET_IPV6,   11, 0,   0 },
    { "::ffff:1.2.3.4", 1, RS_NETTARGET_IPV6,   14, 0,   0 }, /* 混写形 */
    { "::ffff:1.2.3.4:443", 1, RS_NETTARGET_IPV6, 14, 443, 1 }, /* 混写带口：
                          * 剥口主机段是合法 IPv6 而整串不是（尾段 '4:443'
                          * 字符域病态）→ 带口解释成立 */
    { "fe80::1:http",   0, 0, 0, 0, 0 },                     /* 非数字尾——
                          * 剥口不成词，裸串 'http' 段字符域在 IPv6 hex 外
                          * （h/t/p 非 hex）→ 畸形 */
    { "gg::1",          0, 0, 0, 0, 0 },                     /* hex 域外字符 */

    /* ---- 域名族 ---- */
    { "example.com",        1, RS_NETTARGET_DOMAIN, 11, 0,   0 },
    { "example.com:443",    1, RS_NETTARGET_DOMAIN, 11, 443, 1 },
    { "a.b.c.example.com:80", 1, RS_NETTARGET_DOMAIN, 17, 80, 1 },
    { "Example.COM:443",    1, RS_NETTARGET_DOMAIN, 11, 443, 1 }, /* 大小写
                          * 不敏感是匹配面的事——词形面只收成词事实 */
    { "xn--nxasmq6b.example.com:443", 1, RS_NETTARGET_DOMAIN, 24, 443, 1 },
                                                             /* punycode 形 */
    { "host-name.example.com", 1, RS_NETTARGET_DOMAIN, 21, 0, 0 }, /* 连字符合法 */
    { "example.com:0",      1, RS_NETTARGET_DOMAIN, 11, 0,   1 }, /* 口 0 成词
                          * ——服务侧剥口后按「任意端口」纯域名形解析展开 */
    { "-bad.com",           0, 0, 0, 0, 0 },                 /* 标签 '-' 起 */
    { "bad-.com",           0, 0, 0, 0, 0 },                 /* 标签 '-' 止 */
    { ".example.com",       0, 0, 0, 0, 0 },                 /* 首点空标签 */
    { "example..com",       0, 0, 0, 0, 0 },                 /* 连点空标签 */
    { "example.com.",       0, 0, 0, 0, 0 },                 /* 尾点（v1 不引
                          * FQDN 根写法——畸形方向收敛） */
    { "example.com.:80",    0, 0, 0, 0, 0 },                 /* 带口尾点同理 */
    { "example_com",        0, 0, 0, 0, 0 },                 /* 下划线字符域外 */
    { "example.com:443x",   0, 0, 0, 0, 0 },                 /* 口尾挂非数字 */
    { "",                   0, 0, 0, 0, 0 },                 /* 空串 */
    { "*",                  0, 0, 0, 0, 0 },                 /* 通配符不是
                          * 网络目标词（wildcard 语义走 flags 面不走词形面） */
    { "exa mple.com",       0, 0, 0, 0, 0 },                 /* 空白字符域外 */
};

static void test_table(void)
{
    size_t i;

    for (i = 0; i < sizeof(gCases) / sizeof(gCases[0]); i++) {
        const CASE_ROW *c = &gCases[i];
        RS_NETTARGET out;
        int rc;

        memset(&out, 0, sizeof(out));
        rc = rs_nettarget_classify(c->word, &out);
        if (c->valid) {
            if (!rc) {
                failures++;
                printf("FAIL case[%u] '%s': expected valid, got invalid\n",
                       (unsigned)i, c->word);
                continue;
            }
            if (out.kind != c->kind || out.hostLen != c->hostLen ||
                out.port != c->port || out.hasPort != c->hasPort) {
                failures++;
                printf("FAIL case[%u] '%s': got kind=%lu hostLen=%lu port=%lu "
                       "hasPort=%lu, want kind=%lu hostLen=%lu port=%lu hasPort=%lu\n",
                       (unsigned)i, c->word,
                       (unsigned long)out.kind, (unsigned long)out.hostLen,
                       (unsigned long)out.port, (unsigned long)out.hasPort,
                       (unsigned long)c->kind, (unsigned long)c->hostLen,
                       (unsigned long)c->port, (unsigned long)c->hasPort);
            }
        } else {
            if (rc) {
                failures++;
                printf("FAIL case[%u] '%s': expected invalid, got valid "
                       "(kind=%lu hostLen=%lu port=%lu hasPort=%lu)\n",
                       (unsigned)i, c->word,
                       (unsigned long)out.kind, (unsigned long)out.hostLen,
                       (unsigned long)out.port, (unsigned long)out.hasPort);
            }
        }
    }
}

/* 宽串变体：ASCII 零扩展词与窄串同判；非 ASCII 直接畸形 */
static void test_wide_variant(void)
{
    RS_WCHAR wide[64];
    RS_NETTARGET out;
    size_t i;
    const char *ascii = "example.com:443";

    for (i = 0; ascii[i] != '\0'; i++) {
        wide[i] = (RS_WCHAR)(unsigned char)ascii[i];
    }
    wide[i] = 0;
    CHECK(rs_nettarget_classify_w(wide, &out));
    CHECK(out.kind == RS_NETTARGET_DOMAIN && out.port == 443 && out.hasPort == 1);

    /* 非 ASCII 字符（≥0x80）判畸形 */
    wide[0] = 0x4e2d; /* '中' */
    CHECK(!rs_nettarget_classify_w(wide, &out));

    /* NULL 入参不崩且失败 */
    CHECK(!rs_nettarget_classify(NULL, &out));
    CHECK(!rs_nettarget_classify_w(NULL, &out));
}

/* 无口域名与 IP 的 hasPort=0/port=0 语义：服务侧按「任意端口」翻译的
 * 事实锚（词形面如实上报，翻译策略在服务侧成文） */
static void test_bare_host_semantics(void)
{
    RS_NETTARGET out;

    CHECK(rs_nettarget_classify("example.com", &out));
    CHECK(out.hasPort == 0 && out.port == 0);
    CHECK(rs_nettarget_classify("1.2.3.4", &out));
    CHECK(out.hasPort == 0 && out.port == 0);
}

int main(void)
{
    test_table();
    test_wide_variant();
    test_bare_host_semantics();

    if (failures != 0) {
        printf("test_nettarget: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_nettarget: OK\n");
    return 0;
}
