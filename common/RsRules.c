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
