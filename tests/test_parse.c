/*
 * test_parse.c — 持久化行格式锁：往返无损（含空格路径）+ 全部非法输入
 * 解析失败返回 0。宽串构造同 test_match.c 的 w() 辅助。
 */

#include "RsRules.h"

#include <stdio.h>
#include <string.h>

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

static void test_roundtrip(void)
{
    static RS_RULE_TABLE t;
    static RS_RULE_TABLE t2;
    char buf[8192];
    RS_U32 n;

    rs_rules_init(&t);
    /* 含空格的路径：TAB 分隔下必须无损 */
    CHECK(rs_rules_add(&t, RS_ACTION_ALLOW, RS_KIND_FILE,
                       w("C:\\Program Files\\My App\\app.exe"),
                       w("D:\\My Docs\\work dir\\"), RS_RULE_PREFIX));
    CHECK(rs_rules_add(&t, RS_ACTION_BLOCK, RS_KIND_NET,
                       w("browser.exe"), w("*"), RS_RULE_WILDCARD));
    CHECK(rs_rules_add(&t, RS_ACTION_BLOCK, RS_KIND_FILE,
                       w("plain.exe"), w("C:\\plain.txt"), 0));

    n = rs_rules_serialize(&t, buf, sizeof(buf));
    CHECK(n > 0);
    /* 查询模式返回相同长度 */
    CHECK(rs_rules_serialize(&t, NULL, 0) == n);

    rs_rules_init(&t2);
    CHECK(rs_rules_parse(&t2, buf));
    CHECK(t2.count == t.count);

    /* 逐字段核对往返一致 */
    CHECK(t2.rules[0].action == RS_ACTION_ALLOW);
    CHECK(t2.rules[0].kind == RS_KIND_FILE);
    CHECK(t2.rules[0].flags == RS_RULE_PREFIX);
    CHECK(t2.rules[0].process[0] == 'C');
    /* 含空格进程与目录树目标经解析后匹配语义无损 */
    CHECK(rs_rules_match(&t2, RS_KIND_FILE,
                         w("c:\\program files\\my app\\app.exe"),
                         w("D:\\My Docs\\work dir\\sub\\f.txt")) == RS_ACTION_ALLOW);
    CHECK(t2.rules[1].flags == RS_RULE_WILDCARD);
    CHECK(t2.rules[1].target[0] == '*' && t2.rules[1].target[1] == 0);
    CHECK(t2.rules[2].flags == 0);
    /* 空标志序列化为 5 段且末段为空（行尾是 \t\n） */
    CHECK(strstr(buf, "C:\\plain.txt\t\n") != NULL);
}

static void test_parse_line_valid(void)
{
    RS_RULE r;

    CHECK(rs_rules_parse_line("0\t0\tC:\\a b\\app.exe\tD:\\x y\\\tprefix", &r));
    CHECK(r.action == RS_ACTION_ALLOW && r.kind == RS_KIND_FILE);
    CHECK(r.flags == RS_RULE_PREFIX);
    /* "C:\a b\app.exe" 含空格逐字符无损（索引实测：3=a 4=空格 5=b） */
    CHECK(r.process[0] == 'C' && r.process[3] == 'a' &&
          r.process[4] == ' ' && r.process[5] == 'b' && r.process[13] == 'e' &&
          r.process[14] == 0);

    CHECK(rs_rules_parse_line("1\t1\tn.exe\t1.2.3.4:443\twildcard", &r));
    CHECK(r.action == RS_ACTION_BLOCK && r.kind == RS_KIND_NET);
    CHECK(r.flags == RS_RULE_WILDCARD);

    CHECK(rs_rules_parse_line("2\t0\tp.exe\tt.txt\t", &r));
    CHECK(r.action == RS_ACTION_ASK && r.flags == 0);
}

static void test_parse_line_invalid(void)
{
    RS_RULE r;

    /* 段数不对：少段 / 多段 / 空行 */
    CHECK(!rs_rules_parse_line("", &r));
    CHECK(!rs_rules_parse_line("0\t0\tp.exe\tt.txt", &r));
    CHECK(!rs_rules_parse_line("0\t0\tp.exe\tt.txt\t\textra", &r));
    CHECK(!rs_rules_parse_line("0\t0\tp.exe", &r));

    /* 空字段：空进程 / 空目标 / 空动作 / 空类别 */
    CHECK(!rs_rules_parse_line("0\t0\t\tt.txt\t", &r));
    CHECK(!rs_rules_parse_line("0\t0\tp.exe\t\t", &r));
    CHECK(!rs_rules_parse_line("\t0\tp.exe\tt.txt\t", &r));
    CHECK(!rs_rules_parse_line("0\t\tp.exe\tt.txt\t", &r));

    /* 数字域非纯数字 / 超界（strtoul 语义内前导空白属合法，不另加严） */
    CHECK(!rs_rules_parse_line("x\t0\tp.exe\tt.txt\t", &r));
    CHECK(!rs_rules_parse_line("0x\t0\tp.exe\tt.txt\t", &r));
    CHECK(!rs_rules_parse_line("0 \t0\tp.exe\tt.txt\t", &r));
    CHECK(!rs_rules_parse_line("1a\t0\tp.exe\tt.txt\t", &r));
    CHECK(!rs_rules_parse_line("3\t0\tp.exe\tt.txt\t", &r));
    CHECK(!rs_rules_parse_line("0\t2\tp.exe\tt.txt\t", &r));
    CHECK(!rs_rules_parse_line("-1\t0\tp.exe\tt.txt\t", &r));

    /* 标志词非法 / 大小写不符 / 带空白 */
    CHECK(!rs_rules_parse_line("0\t0\tp.exe\tt.txt\tPrefix", &r));
    CHECK(!rs_rules_parse_line("0\t0\tp.exe\tt.txt\tpre", &r));
    CHECK(!rs_rules_parse_line("0\t0\tp.exe\tt.txt\tprefix ", &r));
    CHECK(!rs_rules_parse_line("0\t0\tp.exe\tt.txt\twildcards", &r));

    /* NULL 入参不崩且失败 */
    CHECK(!rs_rules_parse_line(NULL, &r));
    CHECK(!rs_rules_parse_line("0\t0\tp.exe\tt.txt\t", NULL));

    /* 全部非法输入不得入表：parse 级联确认 */
    {
        static RS_RULE_TABLE t;
        rs_rules_init(&t);
        CHECK(!rs_rules_parse(&t, "0\t0\tp.exe\tt.txt\tbad\n"));
        CHECK(t.count == 0);
    }
}

static void test_parse_multi(void)
{
    static RS_RULE_TABLE t;
    rs_rules_init(&t);

    /* 多行 + 空行跳过 + 无结尾换行 */
    CHECK(rs_rules_parse(&t,
                         "0\t0\ta.exe\tT1\t\n"
                         "\n"
                         "1\t1\tb.exe\tT2\twildcard\n"
                         "0\t0\tc.exe\tT3\tprefix"));
    CHECK(t.count == 3);

    /* 中途坏行：已入表不回滚但整体返回 0 */
    rs_rules_init(&t);
    CHECK(!rs_rules_parse(&t,
                          "0\t0\ta.exe\tT1\t\n"
                          "bad line\n"
                          "1\t1\tb.exe\tT2\t\n"));
    CHECK(t.count == 1);
}

static void test_serialize_overflow(void)
{
    static RS_RULE_TABLE t;
    char small[16];
    RS_U32 i;

    rs_rules_init(&t);
    for (i = 0; i < 4; i++) {
        char proc[8];
        char tgt[8];
        proc[0] = (char)('a' + i);
        proc[1] = '.';
        proc[2] = 'e';
        proc[3] = '\0';
        tgt[0] = (char)('T' + i);
        tgt[1] = '\0';
        CHECK(rs_rules_add(&t, RS_ACTION_ALLOW, RS_KIND_FILE, w(proc), w(tgt), 0));
    }
    /* 容量不足：返回 0（截断不算成功） */
    CHECK(rs_rules_serialize(&t, small, sizeof(small)) == 0);
}

int main(void)
{
    test_roundtrip();
    test_parse_line_valid();
    test_parse_line_invalid();
    test_parse_multi();
    test_serialize_overflow();

    if (failures != 0) {
        printf("test_parse: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_parse: OK\n");
    return 0;
}
