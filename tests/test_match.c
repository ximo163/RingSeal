/*
 * test_match.c — 规则匹配语义锁：大小写、前缀边界、通配、类别隔离、
 * 首条命中、删除、删尾再追加。每条断言独立计数，结尾非零即失败。
 *
 * 活文档：这里的语义就是 driver/ 内核等价实现必须复制的语义。
 *
 * 宽串字面量：RS_WCHAR 恒 16 位（见 RsProto.h），测试用运行期辅助
 * 函数 w() 把 ASCII 窄串零扩展为宽串（轮转静态缓冲，勿跨语句复用
 * 超过 8 个）。
 */

#include "RsRules.h"

#include <stdio.h>

static RS_WCHAR wbuf[16][RS_PROCESS_MAX > RS_TARGET_MAX ? RS_PROCESS_MAX : RS_TARGET_MAX];
static int wslot = 0;

/* ASCII 窄串 → RS_WCHAR 宽串（测试辅助，轮转 8 个静态缓冲） */
static const RS_WCHAR *w(const char *s)
{
    RS_WCHAR *out = wbuf[wslot];
    size_t i = 0;
    wslot = (wslot + 1) % 16;
    for (;;) {
        out[i] = (RS_WCHAR)(unsigned char)s[i];
        if (s[i] == '\0') {
            break;
        }
        i++;
    }
    return out;
}

static int failures = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            failures++;                                                 \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
        }                                                               \
    } while (0)

static void test_case_insensitive(void)
{
    static RS_RULE_TABLE t;
    rs_rules_init(&t);
    CHECK(rs_rules_add(&t, RS_ACTION_BLOCK, RS_KIND_FILE,
                       w("C:\\Apps\\evil.exe"), w("C:\\secret\\a.txt"), 0));

    /* 进程与目标都忽略大小写 */
    CHECK(rs_rules_match(&t, RS_KIND_FILE,
                         w("c:\\apps\\EVIL.exe"), w("c:\\SECRET\\A.TXT")) == RS_ACTION_BLOCK);
    /* 整串匹配：进程多一个字符不命中 */
    CHECK(rs_rules_match(&t, RS_KIND_FILE,
                         w("C:\\Apps\\evil.exe2"), w("C:\\secret\\a.txt")) == -1);
    /* 目标多一段不命中（非前缀模式） */
    CHECK(rs_rules_match(&t, RS_KIND_FILE,
                         w("C:\\Apps\\evil.exe"), w("C:\\secret\\a.txt.bak")) == -1);
}

static void test_prefix_boundary(void)
{
    static RS_RULE_TABLE t;
    rs_rules_init(&t);
    /* 目录树规则：目标以 \ 结尾，前缀匹配 */
    CHECK(rs_rules_add(&t, RS_ACTION_ALLOW, RS_KIND_FILE,
                       w("app.exe"), w("C:\\data\\"), RS_RULE_PREFIX));

    /* 目录下的文件命中 */
    CHECK(rs_rules_match(&t, RS_KIND_FILE,
                         w("APP.EXE"), w("C:\\data\\sub\\x.bin")) == RS_ACTION_ALLOW);
    /* 恰好等于前缀本身也命中（前缀语义即如此） */
    CHECK(rs_rules_match(&t, RS_KIND_FILE,
                         w("app.exe"), w("C:\\data\\")) == RS_ACTION_ALLOW);
    /* 前缀边界：C:\database\x 不是 C:\data\ 之下 */
    CHECK(rs_rules_match(&t, RS_KIND_FILE,
                         w("app.exe"), w("C:\\database\\x.bin")) == -1);
    /* 兄弟目录不命中 */
    CHECK(rs_rules_match(&t, RS_KIND_FILE,
                         w("app.exe"), w("C:\\data2\\x.bin")) == -1);
    /* 更短的串不命中 */
    CHECK(rs_rules_match(&t, RS_KIND_FILE,
                         w("app.exe"), w("C:\\da")) == -1);

    /* 无 prefix 标志时同串不享前缀语义 */
    rs_rules_init(&t);
    CHECK(rs_rules_add(&t, RS_ACTION_ALLOW, RS_KIND_FILE,
                       w("app.exe"), w("C:\\data\\"), 0));
    CHECK(rs_rules_match(&t, RS_KIND_FILE,
                         w("app.exe"), w("C:\\data\\x.bin")) == -1);
}

static void test_wildcard(void)
{
    static RS_RULE_TABLE t;
    rs_rules_init(&t);
    CHECK(rs_rules_add(&t, RS_ACTION_BLOCK, RS_KIND_NET,
                       w("browser.exe"), w("*"), RS_RULE_WILDCARD));

    /* 任意目标命中 */
    CHECK(rs_rules_match(&t, RS_KIND_NET,
                         w("browser.exe"), w("1.2.3.4:443")) == RS_ACTION_BLOCK);
    CHECK(rs_rules_match(&t, RS_KIND_NET,
                         w("BROWSER.EXE"), w("[::1]:80")) == RS_ACTION_BLOCK);

    /* 通配只认单独一个 *：带通配标志但目标不是 * 时不通配 */
    rs_rules_init(&t);
    CHECK(rs_rules_add(&t, RS_ACTION_BLOCK, RS_KIND_NET,
                       w("browser.exe"), w("10.0.0.1:80"), RS_RULE_WILDCARD));
    CHECK(rs_rules_match(&t, RS_KIND_NET,
                         w("browser.exe"), w("10.0.0.2:80")) == -1);
    CHECK(rs_rules_match(&t, RS_KIND_NET,
                         w("browser.exe"), w("10.0.0.1:80")) == RS_ACTION_BLOCK);

    /* 目标是 * 但没有通配标志：按字面整串匹配 */
    rs_rules_init(&t);
    CHECK(rs_rules_add(&t, RS_ACTION_BLOCK, RS_KIND_NET,
                       w("browser.exe"), w("*"), 0));
    CHECK(rs_rules_match(&t, RS_KIND_NET,
                         w("browser.exe"), w("1.2.3.4:443")) == -1);
}

static void test_kind_isolation(void)
{
    static RS_RULE_TABLE t;
    rs_rules_init(&t);
    CHECK(rs_rules_add(&t, RS_ACTION_BLOCK, RS_KIND_FILE,
                       w("app.exe"), w("1.2.3.4:443"), 0));
    /* 同串目标在另一类别不命中 */
    CHECK(rs_rules_match(&t, RS_KIND_NET,
                         w("app.exe"), w("1.2.3.4:443")) == -1);
    CHECK(rs_rules_match(&t, RS_KIND_FILE,
                         w("app.exe"), w("1.2.3.4:443")) == RS_ACTION_BLOCK);
}

static void test_first_hit_wins(void)
{
    static RS_RULE_TABLE t;
    rs_rules_init(&t);
    /* 前宽后严：首条命中即返回，宽规则赢 */
    CHECK(rs_rules_add(&t, RS_ACTION_ALLOW, RS_KIND_FILE,
                       w("app.exe"), w("C:\\data\\"), RS_RULE_PREFIX));
    CHECK(rs_rules_add(&t, RS_ACTION_BLOCK, RS_KIND_FILE,
                       w("app.exe"), w("C:\\data\\secret.txt"), 0));
    CHECK(rs_rules_match(&t, RS_KIND_FILE,
                         w("app.exe"), w("C:\\data\\secret.txt")) == RS_ACTION_ALLOW);

    /* 次序优先：颠倒后严规则赢 */
    rs_rules_init(&t);
    CHECK(rs_rules_add(&t, RS_ACTION_BLOCK, RS_KIND_FILE,
                       w("app.exe"), w("C:\\data\\secret.txt"), 0));
    CHECK(rs_rules_add(&t, RS_ACTION_ALLOW, RS_KIND_FILE,
                       w("app.exe"), w("C:\\data\\"), RS_RULE_PREFIX));
    CHECK(rs_rules_match(&t, RS_KIND_FILE,
                         w("app.exe"), w("C:\\data\\secret.txt")) == RS_ACTION_BLOCK);
    CHECK(rs_rules_match(&t, RS_KIND_FILE,
                         w("app.exe"), w("C:\\data\\other.txt")) == RS_ACTION_ALLOW);
}

static void test_delete(void)
{
    static RS_RULE_TABLE t;
    rs_rules_init(&t);
    CHECK(rs_rules_add(&t, RS_ACTION_ALLOW, RS_KIND_FILE,
                       w("a.exe"), w("T1"), 0));
    CHECK(rs_rules_add(&t, RS_ACTION_BLOCK, RS_KIND_FILE,
                       w("b.exe"), w("T2"), 0));
    CHECK(rs_rules_add(&t, RS_ACTION_ALLOW, RS_KIND_FILE,
                       w("c.exe"), w("T3"), 0));
    CHECK(t.count == 3);

    /* 删中间一条，后续前移且次序保持 */
    CHECK(rs_rules_del(&t, 1));
    CHECK(t.count == 2);
    CHECK(rs_rules_match(&t, RS_KIND_FILE, w("a.exe"), w("T1")) == RS_ACTION_ALLOW);
    CHECK(rs_rules_match(&t, RS_KIND_FILE, w("b.exe"), w("T2")) == -1);
    CHECK(rs_rules_match(&t, RS_KIND_FILE, w("c.exe"), w("T3")) == RS_ACTION_ALLOW);

    /* 越界删除失败且表不变 */
    CHECK(!rs_rules_del(&t, 2));
    CHECK(!rs_rules_del(&t, 99));
    CHECK(t.count == 2);

    /* 删空表的任何下标都失败 */
    rs_rules_init(&t);
    CHECK(!rs_rules_del(&t, 0));
}

static void test_delete_tail_then_append(void)
{
    static RS_RULE_TABLE t;
    rs_rules_init(&t);
    CHECK(rs_rules_add(&t, RS_ACTION_ALLOW, RS_KIND_FILE,
                       w("a.exe"), w("T1"), 0));
    CHECK(rs_rules_add(&t, RS_ACTION_BLOCK, RS_KIND_FILE,
                       w("b.exe"), w("T2"), 0));

    /* 删尾再追加：追加落回原尾槽，次序正确 */
    CHECK(rs_rules_del(&t, 1));
    CHECK(t.count == 1);
    CHECK(rs_rules_add(&t, RS_ACTION_BLOCK, RS_KIND_FILE,
                       w("d.exe"), w("T4"), 0));
    CHECK(t.count == 2);
    CHECK(rs_rules_match(&t, RS_KIND_FILE, w("d.exe"), w("T4")) == RS_ACTION_BLOCK);
    CHECK(rs_rules_match(&t, RS_KIND_FILE, w("b.exe"), w("T2")) == -1);
    CHECK(rs_rules_match(&t, RS_KIND_FILE, w("a.exe"), w("T1")) == RS_ACTION_ALLOW);

    /* 首条命中次序：a 仍在 d 之前——给两者同进程时 a 先赢 */
    rs_rules_init(&t);
    CHECK(rs_rules_add(&t, RS_ACTION_ALLOW, RS_KIND_FILE,
                       w("same.exe"), w("T1"), 0));
    CHECK(rs_rules_add(&t, RS_ACTION_BLOCK, RS_KIND_FILE,
                       w("same.exe"), w("T2"), 0));
    CHECK(rs_rules_del(&t, 1));
    CHECK(rs_rules_add(&t, RS_ACTION_BLOCK, RS_KIND_FILE,
                       w("same.exe"), w("T1"), 0));
    CHECK(rs_rules_match(&t, RS_KIND_FILE, w("same.exe"), w("T1")) == RS_ACTION_ALLOW);
}

static void test_add_validation(void)
{
    static RS_RULE_TABLE t;
    rs_rules_init(&t);

    /* 空进程/空目标/非法标志拒绝入表 */
    CHECK(!rs_rules_add(&t, RS_ACTION_ALLOW, RS_KIND_FILE,
                        w(""), w("T"), 0));
    CHECK(!rs_rules_add(&t, RS_ACTION_ALLOW, RS_KIND_FILE,
                        w("a.exe"), w(""), 0));
    CHECK(!rs_rules_add(&t, RS_ACTION_ALLOW, RS_KIND_FILE,
                        w("a.exe"), w("T"), 0x4));
    CHECK(t.count == 0);

    /* NULL 入参不崩且失败 */
    CHECK(!rs_rules_add(&t, RS_ACTION_ALLOW, RS_KIND_FILE, NULL, w("T"), 0));
    CHECK(rs_rules_match(&t, RS_KIND_FILE, NULL, w("T")) == -1);
    CHECK(rs_rules_match(NULL, RS_KIND_FILE, w("a"), w("T")) == -1);
}

int main(void)
{
    test_case_insensitive();
    test_prefix_boundary();
    test_wildcard();
    test_kind_isolation();
    test_first_hit_wins();
    test_delete();
    test_delete_tail_then_append();
    test_add_validation();

    if (failures != 0) {
        printf("test_match: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_match: OK\n");
    return 0;
}
