/*
 * RsRules.h — 便携规则模型与匹配（用户态 common 侧；内核 driver/ 有等价实现，
 * 两态语义必须一致，tests/ 是活文档）。
 *
 * 规则 = (动作, 类别, 进程, 目标)。匹配语义：
 *   - 进程匹配恒为整串、忽略大小写；
 *   - 目标默认整串忽略大小写；RS_RULE_PREFIX 前缀匹配（目录树用，目标串以
 *     '\\' 结尾）；RS_RULE_WILDCARD 且目标为 "*" 时通配该类别一切；
 *   - 表内次序即优先级，首条命中即返回其动作；无命中返回 -1；上限 4096 条。
 *
 * 持久化行格式：TAB 分隔「动作\t类别\t进程\t目标\t标志」，标志为空 / prefix /
 * wildcard；含空格路径无损；解析失败返回 0。
 *
 * 串类型 RS_WCHAR 恒 16 位（Windows 宽字符语义，见 RsProto.h 头注）：
 * 用户态侧 ASCII 域字符串零扩展即得，tests/ 演示用法。
 */

#ifndef RS_RULES_H
#define RS_RULES_H

#include "RsProto.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RS_RULE {
    RS_U32 action;  /* RS_ACTION_ALLOW / RS_ACTION_BLOCK */
    RS_U32 kind;    /* RS_KIND_FILE / RS_KIND_NET */
    RS_U32 flags;   /* 0 / RS_RULE_PREFIX / RS_RULE_WILDCARD */
    RS_WCHAR process[RS_PROCESS_MAX];
    RS_WCHAR target[RS_TARGET_MAX];
} RS_RULE;

typedef struct RS_RULE_TABLE {
    RS_RULE rules[RS_RULE_MAX];
    RS_U32 count;
} RS_RULE_TABLE;

void rs_rules_init(RS_RULE_TABLE *table);

/* 追加到表尾；满 4096 或入参非法返回 0，成功返回 1。 */
int rs_rules_add(RS_RULE_TABLE *table, RS_U32 action, RS_U32 kind,
                 const RS_WCHAR *process, const RS_WCHAR *target, RS_U32 flags);

/* 按下标删除（0..count-1），后续规则前移保持次序；越界返回 0。 */
int rs_rules_del(RS_RULE_TABLE *table, RS_U32 index);

/* 依序匹配：kind 隔离、进程整串忽略大小写、目标按 flags 语义；
 * 命中返回该规则的 action，无命中返回 -1。 */
int rs_rules_match(const RS_RULE_TABLE *table, RS_U32 kind,
                   const RS_WCHAR *process, const RS_WCHAR *target);

/* 序列化：每行「动作\t类别\t进程\t目标\t标志\n」，标志空 / prefix / wildcard。
 * 写满 buf（含 NUL）前截断则返回 0；成功返回写入字节数（不含 NUL）。
 * buf 为 NULL 或 cap 为 0 时返回需要的字节数（不含 NUL）。 */
RS_U32 rs_rules_serialize(const RS_RULE_TABLE *table, char *buf, RS_U32 cap);

/* 解析一行（不含 \n）到 out；格式非法或字段超容量返回 0，成功返回 1。 */
int rs_rules_parse_line(const char *line, RS_RULE *out);

/* 解析整段文本（\n 分行，空行跳过）追加进 table；任一行非法或表满
 * 返回 0（已入表的不回滚），全量成功返回 1。 */
int rs_rules_parse(RS_RULE_TABLE *table, const char *text);

/* ------------------------------------------------------------------ */
/* 网络目标词形判别（issue #39 域名粒度落地的 common 纯函数面）          */
/*                                                                      */
/* 内核联网匹配面只认字面 ip:port（IP-only 契约，RsProto.h RS_KERNEL_ASK */
/* 注释成文）——用户/弹框递进来的域名形目标必须在服务侧解析展开成等价     */
/* ip:port 规则后才入表。本组函数是「目标词是什么形」的唯一权威判别：    */
/* 服务（SvcRules/SvcUiPipe）与主界面提示文案两端共用，tests/ 锁语义。   */
/*                                                                      */
/* 词面三形：                                                           */
/*   IPv4 字面量  —— 四段点分十进制，每段 1–3 位、值 ≤255；可带           */
/*     ":port" 尾（端口十进制 0–65535 至多 5 位）。                       */
/*   IPv6 字面量  —— 含 ':' 且字符域只出十六进制 digit 与 ':'（可带       */
/*     尾点分四段混写，混写段按 IPv4 段规则校验）；可带 ":port" 尾。      */
/*     端口截取从末位冒号试、要求剥口后剩余串本身是合法 IPv6 字面量，     */
/*     故裸串（无端口）与带口串各自成词：'::1' 是裸地址不是「: 配空口」。 */
/*   域名        —— 非上述两形、且字符域只出 [A-Za-z0-9.-] 的可解析词：   */
/*     标签 1–63 字符、不以 '-' 起止、至少含一个字母（全数字+点的词       */
/*     已被 IPv4 面或病态面分走）；可带 ":port" 尾，带口时主机段尾点      */
/*     （'example.com.:80'）病态——尾点是 FQDN 合法形但本仓词面不引        */
/*     （v1 域名根写法不进词面，畸形方向收敛）。                         */
/* 判别纯函数、零平台依赖：DNS 解析本身在服务侧（GetAddrInfoW）做，       */
/* 本面只管「这个词需不需要解析、口在哪」。                              */
/*                                                                      */
/* out 可空；hostLen/port 只在返回 1（成词）时写。词面外的词            */
/* （空串、空白、字符域外字符、段/口病态）一律返回 0——调用方按「畸形      */
/* 目标」报错，不静默入表。                                             */
/* ------------------------------------------------------------------ */

/* 端口十进制截取结果：port 写入解析出的端口值（0–65535）。 */
typedef struct RS_NETTARGET {
    RS_U32 kind;    /* RS_NETTARGET_* 三形之一 */
    RS_U32 hostLen; /* 主机段字符数（词内前缀长，不含 ":port" 尾） */
    RS_U32 port;    /* 带口时的端口值；无口为 0（语义见下） */
    RS_U32 hasPort; /* 1=词面带 ":port" 尾（port 有效）；0=裸主机 */
} RS_NETTARGET;

#define RS_NETTARGET_IPV4   1u
#define RS_NETTARGET_IPV6   2u
#define RS_NETTARGET_DOMAIN 3u

/* 判别 s（NUL 终止窄串，ASCII 域——词面字符全在 ASCII）的目标词形。
 * 成词返回 1 并按形填 out；畸形返回 0。 */
int rs_nettarget_classify(const char *s, RS_NETTARGET *out);

/* 宽串变体：逐字符零收缩到窄串再判（词面字符全在 ASCII 域——非 ASCII
 * 字符直接判畸形）。cap 以内存语义防御，源超 RS_TARGET_MAX 判畸形。 */
int rs_nettarget_classify_w(const RS_WCHAR *s, RS_NETTARGET *out);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* RS_RULES_H */
