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

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* RS_RULES_H */
